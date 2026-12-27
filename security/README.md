# Security by design: identity, authorization, secrets, isolation and abuse

Security is a system-design topic because almost every serious breach is a *design* failure, not
an exotic exploit: a password table hashed with a fast function, a token nobody can revoke, a
tenant filter one code path forgot, a server that fetches any URL a user gives it, a log the
intruder could edit. This folder builds the defensive mechanisms from scratch: salted slow
password hashes with upgrade paths, JWT-style tokens with key rotation and the verifier bugs that
broke real libraries, refresh-token rotation with reuse detection, a **Zanzibar** authorization
engine with zookies and a Leopard-style index, envelope encryption with crypto-shredding,
RFC 6962 Merkle audit logs with inclusion and consistency proofs, a credential-stuffing
simulation, row-level tenant isolation, enterprise federation (SAML-style assertions, per-tenant
identity providers, SCIM vs JIT provisioning), and what each of these does when the security
plane itself is down. No crypto library, no auth framework: you see every line, and a check
proves each claim next to a deliberately broken variant.

> **Prerequisite:** [`../api_design/`](../api_design/) (section 11: API keys, OAuth, JWT basics,
> object-level authorization; section 7: HMAC-signed webhooks and the timing attack),
> [`../networking/`](../networking/) (TLS handshakes, load balancers, CDNs),
> [`../reliability/`](../reliability/) (rate-limiting algorithms, load shedding),
> [`../architecture/`](../architecture/) (multi-tenancy models, crypto-shredding in event
> sourcing), [`../observability/`](../observability/) (logs and incident response).
>
> **Used by:** [`../interviews/17-payment-system.md`](../interviews/17-payment-system.md) (secrets,
> audit, PCI scope), [`../interviews/11-file-sync.md`](../interviews/11-file-sync.md) and
> [`../interviews/20-collaborative-editor.md`](../interviews/20-collaborative-editor.md)
> (sharing ACLs: Zanzibar), [`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md)
> (abuse limits), [`../interviews/28-ci-cd-platform.md`](../interviews/28-ci-cd-platform.md)
> (secrets, supply chain, signed artifacts),
> [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)
> (multi-tenant isolation, abuse), [`../interviews/27-instagram.md`](../interviews/27-instagram.md)
> and [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md) (auth, privacy,
> deletion), [`../interviews/07-notification-system.md`](../interviews/07-notification-system.md)
> (signed webhooks).

<!-- maths -->
> **Maths for this module:** [Surprise in bits](https://github.com/aman1117/math/blob/main/information/README.md#surprise-in-bits) (password strength) · [Hash functions](https://github.com/aman1117/math/blob/main/number_theory/README.md#hash-functions) (passwords and tokens) · [Public keys](https://github.com/aman1117/math/blob/main/number_theory/README.md#public-keys) (TLS) · [The birthday problem](https://github.com/aman1117/math/blob/main/probability/README.md#the-birthday-problem) (collisions) · [Expected value](https://github.com/aman1117/math/blob/main/expectation/README.md#expected-value) (how long guessing takes) · [Trees](https://github.com/aman1117/math/blob/main/graphs/README.md#trees) (transparency logs). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#security).
<!-- /maths -->

## Files

Each header holds the logic of one topic, and a small program of the same name prints its results:
`passwords.hpp` goes with `./run security/passwords`.

| File | What it teaches |
|------|-----------------|
| `passwords.hpp` | `hash_password` (PBKDF2-HMAC-SHA256, salt, self-describing format), constant-time `verify_password`, `needs_rehash`, `UserStore::login` (rehash on login), `wrap_legacy`, `crack` (salted vs unsalted work), `years_to_crack`. |
| `pbkdf2.hpp` | PBKDF2 at its real price: two SHA-256 compressions per iteration. |
| `tokens.hpp` | `issue` / `verify` (HS256, RS256 with a toy RSA), `KeyRing::rotate`, `naive_verify` and two forgeries, `recover_mac_by_timing`, `RefreshTokenService` (rotation, reuse detection), `theft_simulation`, `revocation_exposure`, `ReplayGuard`. |
| `zanzibar.hpp` | MVCC `TupleStore`, userset rewrites, `Zanzibar::check` (dispatches, cycle cuts, cache), `expand`, `brute_force` fixpoint, `LeopardIndex`, `fanout_experiment`, `new_enemy_simulation`. |
| `envelope.hpp` | A **toy** AEAD (encrypt-then-MAC; use AES-GCM in production) and its broken variants, `KMS`, `EnvelopeStore` (root → tenant key → DEK), `rotate_root`, `rotate_tenant_key`, `shred_tenant`, `rotation_cost`. |
| `audit_log.hpp` | Hash chain, `MerkleLog` (RFC 6962 inclusion and consistency proofs), RFC 9162 verifiers, `second_preimage_demo`. |
| `abuse.hpp` | `PwnedRangeServer` + `is_breached` (k-anonymity), `credential_stuffing` with five defence layers and two botnet sizes. |
| `rls.hpp` | A WHERE parser, `naive_concat`, `paren_concat`, `scoped_query`, `Table::enable_rls`, IDOR, `leak_rates`. |
| `federation.hpp` | `IdP::issue` (signed SAML-shaped responses), `ServiceProvider::acs` (every check an assertion consumer service needs, in the right order, with session-bound request IDs), `naive_acs` + `wrap_attack` (signature wrapping, email linking, login CSRF), `discover` (home-realm discovery from verified domains), `lifecycle_simulation` (JIT vs SCIM). |
| `degraded.hpp` | `Cache` with TTL and stale-if-error, `verifier_outage` (JWKS down: fail closed vs open), `revocation_staleness`, `key_rollover`, `kms_outage` (DEK cache), `cert_expiry_fraction` vs `cert_expiry_formula` (CA outage). |
| `bigint.hpp`, `random_bytes.hpp` | Two helpers: whole numbers of any size for the toy RSA; where salts, keys and nonces come from. |
| `security_check.cpp` | 58 checks in ~2 s: every mechanism against brute force, a formula or an invariant, with 16 explicit negative controls. |
| `zanzibar_visual.cpp` | A Check walking doc → folder → nested groups → user; the cache; Leopard; a stale snapshot vs the zookie. |
| `make_figures.cpp` → `images/` | The eight figures in this README, from the code above (~3 s). |

### Suggested order

1. Read sections 1–2. Run `./run security/passwords` (1–2 s): it times PBKDF2 on your
   machine and prints the attacker table.
2. Read sections 3–5 with `tokens.hpp` open (`verify`, `naive_verify`, `RefreshTokenService`).
   Run `./run security/tokens` (< 1 s): two forged admin tokens pass the naive verifier.
3. Read section 6, then sections 7–9 and run `./run security/zanzibar_visual` (press Enter through
   five steps, or add `--no-pause`), then `./run security/zanzibar` (< 1 s).
4. Read section 10 and run `./run security/rls` (< 1 s).
5. Read sections 11–13 and run `./run security/envelope` (~1 s).
6. Read sections 14–15 and run `./run security/abuse` (~2 s).
7. Read section 16 and run `./run security/audit_log` (< 1 s); then section 17.
8. Go back to the end of section 5 (enterprise federation) and run `./run security/federation`
   (< 1 s); then read section 18 with `./run security/degraded` (< 1 s).
9. Run `./run security/security_check` (~2 s): every claim so far, checked.
10. Read the case studies and the principal lens, answer the interview questions out loud, and
    do the exercises.

Redraw the pictures with `./run security/make_figures`. Run everything from the repo root; `./run`
compiles a program the first time you use it. Nothing touches the network, and apart from the
timings in `passwords` and `security_check` every program prints the same numbers on every run.

> **Safety note.** The cipher in `envelope.hpp` and the RSA in `tokens.hpp` are teaching toys:
> they show the *structure* of the real thing and the ways it breaks. In production use AES-GCM
> or ChaCha20-Poly1305, Ed25519/ECDSA/RSA-PSS, Argon2id (or scrypt/bcrypt) from vetted libraries,
> and a managed KMS or HSM. The rule is "don't roll your own crypto"; this folder rolls its own so
> that you understand what you are buying.

---

## 1. Security is a design property: threat models, trust boundaries, blast radius

**The problem.** "We'll add security later" ends with a penetration test that finds every internal
service trusting every other one, the admin API behind the public load balancer, and one credential
that reads every customer's data. These are architecture decisions: you cannot repair them in two
weeks.

**The mechanism: threat modelling as a design-review step.** Draw the data-flow diagram, mark the
**trust boundaries** (where data crosses from less to more trusted: internet → edge, edge →
service, service → database, your code → a third party), and at every boundary ask Microsoft's
**STRIDE** questions:

| Threat | Property violated | Example | Typical control (section) |
|---|---|---|---|
| **S**poofing | authentication | stolen session cookie, forged JWT | slow hashes, MFA, signed short tokens (2–5) |
| **T**ampering | integrity | flipped ciphertext byte, edited audit row | MACs/AEAD, signatures, Merkle logs (11, 16) |
| **R**epudiation | non-repudiation | "I never approved that payout" | tamper-evident audit log with actor identity (16) |
| **I**nformation disclosure | confidentiality | cross-tenant query, SSRF to metadata | tenant scoping, RLS, egress control (10, 15) |
| **D**enial of service | availability | credential stuffing burning CPU on hashes | rate limits, challenges, edge scrubbing (14) |
| **E**levation of privilege | authorization | IDOR, `alg: none`, confused deputy | per-object checks, pinned algorithms (3, 7–8) |

```mermaid
flowchart LR
    U["Browser / mobile app"] -->|"TLS"| EDGE["Edge: CDN, WAF,<br/>DDoS scrubbing, bot checks"]
    EDGE --> GW["API gateway<br/>authn, coarse authz,<br/>rate limits"]
    GW -->|"mTLS + user token"| SVC["Service<br/>per-object authz"]
    SVC -->|"check"| AUTHZ["Authorization service<br/>(Zanzibar-style)"]
    SVC -->|"tenant-scoped session"| DB[("Database<br/>row-level security")]
    SVC -->|"wrap / unwrap DEK"| KMS["KMS / HSM"]
    SVC -->|"egress proxy only"| EXT["Third-party APIs,<br/>webhook URLs"]
    SVC --> AUD["Append-only audit log"]
    IDP["Identity provider<br/>OIDC, MFA"] -.->|"tokens"| GW
```

Every arrow above crosses a trust boundary and needs an answer to: *who is calling, what may they
do, what if this hop is compromised?* **Blast radius** is the question behind the question: when
(not if) one component is compromised, what else falls? A database credential that reads every
tenant has a blast radius of "the company"; a per-tenant key, a per-service identity with least
privilege and a cell boundary ([`../reliability/`](../reliability/) section 14) shrink it.

**Defence in depth needs independent layers.** Three layers that each stop 90% of the attacks let
through $0.1 \times 0.1 \times 0.1 = 0.001$ of them, but only if they fail independently. Three
checks that read the same forged header fail together: what fools one fools all three, so they let
through 0.1, not 0.001 (section 14 measures real layers). **When not to go further:** threat
modelling is proportional; an internal dashboard of public data needs SSO, a payments ledger needs
this whole module.

## 2. Password storage: salts, work factors and the attacker's arithmetic

**The problem.** Assume the password table leaks (a backup, an injection, an insider). Users
reuse passwords, so each reversed hash unlocks accounts elsewhere too (section 14). Encryption
doesn't help (the key sits on the same servers): you need a one-way function that is **expensive
to guess against**.

**The mechanism** (`passwords.hpp`):

```cpp
inline std::string hash_password(const std::string& password, int iterations = DEFAULT_ITERATIONS,
                                 const std::string& salt = os_random_bytes(SALT_BYTES)) {
    const std::string hash = pbkdf2_sha256(password, salt, iterations);
    const auto text = [](const std::string& bytes) { return rstrip(base64(bytes), "="); };
    return ALGO + "$" + std::to_string(iterations) + "$" + text(salt) + "$" + text(hash);
}
```

Three ideas, each measured by the check:

1. **A random salt per user.** Without one, equal passwords give equal hashes (200 SHA-1 hashes
   of `hunter2`: **1** distinct value; salted: **200**) and the attacker hashes the wordlist once
   for all users. `crack`, 120 users, 150 words: **150** hashes unsalted vs **9,724** salted. With
   salts the attacker tries the words one by one for each user and stops at the right one. On average
   that is halfway down the list, after $(150 + 1)/2 = 75.5$ words, so we expect
   $120 \times 75.5 = 9{,}060$ hashes; here, by chance, the passwords sat a little further down. Salt
   also kills rainbow tables.
2. **A work factor.** PBKDF2 runs HMAC-SHA256 $N$ times, and every HMAC hashes twice (one hash inside
   the other), so one guess costs about $2N$ SHA-256 compressions (one compression mixes in one
   64-byte block; `pbkdf2.hpp` shows why each hash needs only one). One high-end GPU does on the order
   of $10^{10}$ of them per second, so:

   $$\text{guesses/s} \approx \frac{10^{10}}{2N} \qquad \text{average time to crack} = \frac{2^{H-1}}{\text{guesses/s}}$$

   $H$ is the **entropy** of the password in bits: the base-2 logarithm of the number of equally
   likely passwords. There are $26^8$ passwords of 8 random lowercase letters, so
   $H = 8 \log_2 26 = 37.6$. Why $2^{H-1}$ and not $2^H$? To find one of $n$ equally likely items you
   need $(n + 1)/2$ tries on average (3 items: $(1 + 2 + 3)/3 = 2$), so about half of all $2^H$. At
   $N = 600{,}000$ the attacker makes **8,333 guesses/s per GPU** instead of $10^{10}$, a factor of
   1.2 million.
3. **Memory hardness.** SHA-256 needs no memory, so GPUs run thousands of guesses in parallel.
   **Argon2id** and **scrypt** make each guess touch MiBs: 24 GiB fits only
   $24 \cdot 1024 / 19 \approx 1{,}300$ concurrent 19-MiB guesses. (Both are long programs; this
   module uses PBKDF2, which needs only SHA-256, in their place.)

The attacker table from `./run security/passwords` (expected time for one GPU to crack one
hash):

| Password | Entropy | SHA-256, 1 round | PBKDF2 1,000 | PBKDF2 600,000 |
|---|---|---|---|---|
| in the top 1M of a breach list | ~20 bits | 52 µs | 105 ms | **1 min** |
| 8 random lowercase | 37.6 bits | 10 s | 6 hours | 145 days |
| 8 random printable ASCII | 52.6 bits | 4 days | 21 years | 12,614 years |
| 4 random diceware words | 51.7 bits | 2 days | 12 years | 6,951 years |
| 6 random diceware words | 77.5 bits | 350,270 years | 7.0e8 years | 4.2e11 years |

One cell, step by step: 8 random printable characters have $H = 8 \log_2 95 = 52.56$ bits, so the
attacker needs $2^{51.56} = 3.3 \times 10^{15}$ guesses on average. At 8,333 per second that takes
$4 \times 10^{11}$ seconds, or about 12,600 years.

The work factor buys a constant (×1.2 million): it rescues *medium* passwords, not `Summer2024!`,
which is why NIST SP 800-63B says to **reject passwords found in breach corpora** (section 14)
instead of demanding special characters and regular changes. And 1,000 rented GPUs divide every cell
by 1,000.

![Attacker cost vs work factor, and the defender's CPU bill](images/password_cost.svg)

**What to look at:** left, on every line ten times the iterations take ten times the time (both axes
are logarithmic): the work factor is a linear tax on the attacker. The ✕ at 1 iteration is one plain
SHA-256. At the dashed 600k line an 8-character random password moves from days to ~12,600
GPU-years, while the top-1M breached password still falls in a minute: no work factor saves a
guessable password. Right, the same tax on *you*. We assume ~1.6 million PBKDF2 iterations per second
on one modern server core (`passwords` times yours: 0.2–0.4 s for 600k on the laptop used to write
this). One login then costs 600,000 / 1.6 million = 0.375 s of CPU time, so 1,000 logins/s at peak
keep **~375 cores** busy hashing. That is why login endpoints are rate-limited *before* the hash (an
attacker can make you burn CPU) and why some large sites hash on a dedicated pool.

**Parameters** (approximate; re-check the current OWASP Password Storage Cheat Sheet): its 2023
revision lists Argon2id with 19 MiB, 2 iterations, parallelism 1; scrypt with
$N = 2^{17}, r = 8, p = 1$ (its memory is $128 \cdot N \cdot r$ bytes, here 128 MiB); bcrypt cost ≥
10 (it reads only 72 bytes of input); PBKDF2-HMAC-SHA256 with 600,000 iterations where FIPS requires
it.

**Operating it.** The parameters travel with the hash, so `UserStore::login` can **rehash on login**
when `needs_rehash` says it is weaker than policy, and `wrap_all_legacy` protects the rows of users
who never come back, today, by hashing the *old hash*: `PBKDF2(SHA1(pw))` (the check: 30 rows
wrapped, 60 rehashes on login, wrong passwords change nothing). Do equal work for unknown usernames
so timing doesn't reveal accounts. A **pepper** (a key kept in a KMS, not the database) makes a
stolen table useless on its own. **When not to use passwords:** passkeys (section 5); workload
identity for machines (section 6).

## 3. Sessions vs tokens, and verifying a JWT without getting owned

**The problem.** After login, every request must prove who sent it:

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Server-side session | random ID in an `HttpOnly; Secure; SameSite` cookie, row in Redis/DB | instant revocation; tiny; no crypto to get wrong | a lookup per request on the critical path | web apps with one backend |
| Self-contained token (JWT) | signed claims (`sub`, `aud`, `exp`, `scope`) verified locally | no lookup; any service or region verifies | **no revocation before `exp`** without a lookup; size; easy to misuse | short-lived service-to-service access, federation |
| Hybrid | minutes-long JWT + server-side refresh token (section 4) | cheap checks, bounded exposure, revocation at refresh | two token types | the default for APIs and mobile |

**Revocation is the price of statelessness.** A client replaces its token once per TTL, and a
revocation at a random moment is equally likely to fall anywhere in that cycle. So a revoked token
stays valid for a time that is uniform on $[0, \text{TTL}]$: **mean TTL/2, worst case TTL**
(`revocation_exposure`: 452 s for a 900 s TTL). The other side is refresh traffic. At a 1-minute
TTL, 10 million sessions refresh 10,000,000 / 60 = **166,667 times a second**; at 15 minutes 11,111
times, at 1 hour 2,778 times (figure in section 4). A `jti` **denylist** (size revocations/s × TTL)
restores instant revocation but brings back the lookup: use it for high-value actions.

**The verifier, in the right order** (`tokens.hpp`):

```cpp
const Json kid = header.get("kid");
const Key* key = kid.is_string() ? ring.lookup(kid.str(), now) : nullptr;  // OUR key ring decides which keys exist
if (!key) return {false, "unknown or retired kid"};
if (header.get("alg") != key->alg) return {false, "alg does not match the key"};  // the KEY decides the algorithm
if (!key->verify(part[0] + "." + part[1], signature)) return {false, "bad signature"};  // in constant time

const Json claims = Json::parse(unb64url(part[1]));  // only now trust the payload
// then: iss, aud (one string or a list), exp and nbf with 30 s leeway
```

Nothing in the token is trusted until the signature has been verified with a key **and an
algorithm the server chose**. [`../api_design/`](../api_design/) section 11 lists the JWT
pitfalls and its case study 15.7 tells the 2015 library disclosures; here you build the verifier
and break it. `naive_verify` does what several JWT libraries did before 2015: it reads `alg` from
the header. The check forges two admin tokens without any secret:

```
alg=none               naive: (True, 'ok')  ours: (False, 'alg does not match the key')
HS256 with public key  naive: (True, 'ok')  ours: (False, 'alg does not match the key')
```

The second is **key confusion**: the service publishes its RSA *public* key (that is what public
keys are for); the attacker HMACs a token with those public bytes as the "secret" and sets
`alg: HS256`; a verifier that picks the algorithm from the header computes the same HMAC and
accepts. Two more classic holes, each a negative control in the check: a verifier with **no `aud`
check** accepts a token minted for the billing service at the admin service (any token for any
service: a confused deputy), and an **early-exit `==`** on the signature leaks it byte by byte.
Think of a lock with 3 digits that clicks at every right digit: you need at most 3 × 10 = 30 tries
instead of $10^3$. In the same way `recover_mac_by_timing` recovers a 32-byte HMAC in at most **8,192
oracle queries** (32 × 256) instead of $2^{256}$ (the same attack `api_design/webhooks.hpp` runs
against webhook signatures, its section 7); against `constant_compare` the same attack guesses blind.
Over a network the leak is noisy and needs many samples per guess, but it is real, and the fix
(`constant_time_equal`: always compare all bytes) is free.

**Key rotation without a flag day** (a day on which everybody must switch at the same moment).
`KeyRing::rotate` makes the new key the signer and keeps the old `kid` verify-only for a grace
window ≥ the longest token lifetime (the check: accepted 10 minutes after rotation, rejected after
the 1-hour window). Verifiers fetch public keys from a **JWKS** endpoint (RFC 7517) and refetch,
rate-limited, on an unknown `kid`. Across teams prefer asymmetric signatures: with HS256 every
verifier can also *mint* tokens. Also (RFC 8725): no secrets or personal data in the payload (it is
base64, not encryption), and sender-constrained tokens (mTLS-bound, RFC 8705, or DPoP, RFC 9449)
where a stolen token must be useless. **When not to use JWTs:** one web app with one backend; a
session cookie is simpler and revocable.

## 4. Refresh tokens: rotation and reuse detection

**The problem.** A static refresh token valid for 30 days gives whoever copies it (malware, a
leaked log, a device backup) 30 days of silent access.

**The mechanism** (`RefreshTokenService`, as in the OAuth 2.0 Security BCP): refresh tokens are
server-side records in a **family** per login. Each use returns a *new* token and marks the old
one used (**rotation**). A used token presented again means two parties hold the family and the
server can't tell which is the thief, so it **revokes the family** (**reuse detection**):

```cpp
if (it->second.used) {
    if (!policy_.detect_reuse) return {Refresh::used};
    family.revoked = true;  // everyone in this family is logged out
    return {Refresh::reuse_detected};
}
```

The check: `t0` → `t1` (`ok`), replay `t0` → `reuse_detected`, then `t1` → `revoked`; the victim
logs in again. Without detection the replay is merely refused and the *newer* token survives: a
thief who refreshes first keeps the session and the victim gets logged out.

`theft_simulation` steals the victim's refresh token at a random moment of their working day;
the thief refreshes every 15 minutes around the clock, the victim every 15 minutes while online
(09:00–17:00); 200 thefts (seeds 0–199, the same in `tokens.cpp`, the check and the figure),
7-day horizon:

| Policy | Attacker access, mean | Worst of 200 |
|---|---|---|
| static refresh token (no rotation) | 168.0 h | 168.0 h |
| rotation, no reuse detection | 163.8 h | 168.0 h |
| rotation + reuse detection | **0.6 h** | 16.3 h |

![Access-token lifetime trade-off and stolen refresh tokens](images/token_tradeoffs.svg)

**What to look at:** left, the two costs move in opposite directions: a 1-minute access token is
revoked within 30 s on average but costs 166,667 refreshes/s for 10 million sessions; a 24-hour token
costs 116/s but a revoked one keeps working for 12 hours on average. (The point where the curves cross
has no meaning: they belong to different axes.) Most systems settle at 5–15 minutes. Right,
rotation *alone* barely helps (the thief refreshes immediately and wins the race); reuse detection
cuts the mean to 0.6 h. The worst case, 16.3 h, is a theft just before 17:00: detection needs the
victim to come back online and present the old token. Reuse detection is only as fast as the
legitimate client's next refresh; sender-constrained tokens (DPoP, mTLS) close the gap by making a
copied token useless.

**Trade-offs.** Rotation makes every refresh a write, and unreliable networks cause *benign*
(harmless) reuse (the response with the new token is lost, the app retries with the old one): allow
a reuse grace of a few seconds or return the same successor to a retried request.

## 5. OAuth 2.0, OpenID Connect, MFA and passkeys

**The problem.** A third-party app needs to read a user's calendar without learning their
password, and your mobile app should sign in through your identity provider without handling
passwords itself.

**OAuth 2.0** (RFC 6749) is *delegated authorization*: the user consents, and the client receives
an **access token** scoped to what was granted. **OpenID Connect** adds *authentication* on top:
an **ID token** (a JWT whose `aud` is the client) that says who logged in. Which token is for
what is a classic interview question: the ID token is for the client to learn the user's
identity, the access token is for calling the resource server, and the refresh token goes only to
the authorization server.

```mermaid
sequenceDiagram
    participant U as User browser
    participant C as Client app
    participant A as Authorization server
    participant R as Resource API
    C->>C: make code_verifier, code_challenge = SHA256 of it
    C->>U: redirect to A with client_id, scope, state, code_challenge
    U->>A: log in, MFA, consent
    A->>U: redirect back with one-time code and state
    U->>C: code and state, client checks state
    C->>A: POST /token with code and code_verifier
    A->>A: SHA256 of verifier must equal stored challenge
    A-->>C: access token, refresh token, ID token
    C->>R: GET /calendar with Bearer access token
    R->>R: verify signature, iss, aud, exp, scope
```

Flows: **authorization code + PKCE** (RFC 7636) for every user-facing client (a stolen code is
useless without `code_verifier`); **client credentials** for services with no user (prefer mTLS
or signed-JWT client auth to shared secrets); **device authorization** for TVs and CLIs. Implicit
and password grants are deprecated by the OAuth 2.0 Security BCP (RFC 9700).

**MFA and passkeys.** SMS codes can be stolen by moving the victim's phone number to another SIM
card. TOTP codes (the 6 digits of an authenticator app) and push approvals can be phished in real
time, and push approvals can be repeated until a tired user accepts. **WebAuthn/FIDO2 passkeys**
sign a challenge with a per-site key bound to the origin, so a look-alike domain gets a useless
signature, and the server stores only a public key. Require phishing-resistant MFA for admin and
production access. **When not to use OAuth:** a first-party app with its own login needs a session
cookie, not delegation.

### Enterprise federation: SAML, OIDC, one IdP per tenant, SCIM and JIT

**The problem.** A B2B SaaS sells to companies that already run an identity provider (Microsoft
Entra ID, Okta, Google Workspace, Ping). Their security teams require three things: employees
sign in through the corporate IdP (its MFA, its policies), access ends when HR terminates
someone, and nobody from another customer can ever sign in as one of their users.

| | SAML 2.0 (OASIS, 2005) | OpenID Connect (2014) |
|---|---|---|
| The statement | XML assertion; an XML-DSig signature that *references* one element by ID | ID token: a JWT (section 3) |
| Delivery | the browser POSTs it to your assertion consumer service (ACS) | authorization code + PKCE, then a back-channel token request |
| IdP keys | certificate in per-tenant metadata | `jwks_uri` from the discovery document |
| Where it is common | enterprise SSO into SaaS, older apps | modern web and mobile, consumer and enterprise |
| Classic bugs | signature wrapping, canonicalization and comment tricks | `alg`, `aud`, `iss`, `nonce` checks (section 3) |

```mermaid
sequenceDiagram
    participant U as Browser
    participant SP as Your app (SP)
    participant IdP as Acme's IdP
    U->>SP: sign in as ceo@acme.com
    Note over SP: acme.com is a verified domain of tenant acme
    SP->>U: redirect with AuthnRequest id _9f3c (128 random bits), bound to this browser session
    U->>IdP: authenticate, MFA
    IdP->>U: form auto-posting a signed Response, InResponseTo _9f3c
    U->>SP: POST /sso/acs with the session cookie
    Note over SP: one assertion, signed by acme's IdP, then _9f3c pending for THIS session, audience, recipient, expiry, id unseen
    SP->>U: session for account acme + issuer + subject
```

**What the ACS must check** (`ServiceProvider::acs`), in this order:

0. Parse safely, and read only what was signed. The `SAMLResponse` is base64 XML that any
   unauthenticated browser can POST, and it is parsed *before* any signature check, so the parser
   must be hardened: DTDs and external entities disabled (XXE: an entity pointing at
   `file:///etc/passwd` or an internal URL turns your ACS into a file reader or SSRF proxy), entity
   expansion and document size and depth capped ("billion laughs"). With libxml2 in C or C++ that
   means the option `XML_PARSE_NONET`, and never `XML_PARSE_NOENT`, `XML_PARSE_DTDLOAD` or
   `XML_PARSE_HUGE`; in Python, use `defusedxml`. Then take identity only from the element the
   signature covers, as canonicalized and verified, with comment-aware text extraction. This is the
   "comment tricks" row of the table: exclusive canonicalization drops comments, so a comment
   inserted into a signed value does not break the signature. In 2018 Duo Labs showed that mallory,
   holding a genuine IdP account named `ceo@acme.com.evil.com`, could edit her signed NameID to
   `ceo@acme.com<!---->.evil.com`; the signature still verified, and a library whose text getter
   returns only the first text node read `ceo@acme.com`. Several SAML libraries (Python, Ruby, Node
   and C++ ones among them) were affected, tracked as CVE-2017-11427 and related CVEs (see the
   vendor advisories for the exact IDs). The simulation models messages as C++ structs, not as XML,
   so this step is outside `federation.hpp`; it is about which parser and which text API your
   library uses.
1. Exactly one assertion, and it is the element the signature references.
2. The issuer is the IdP configured for the tenant this request ID was issued for, and the
   signature verifies with that IdP's key.
3. Only now, `InResponseTo`: it names a pending request **issued to this browser session**
   (session cookie or RelayState), and is used up once. Request IDs are 128 random bits
   (`os_random_bytes(16)`), so they can't be guessed: a billion guesses a second since the Big Bang
   would hit a given one with a chance of about $10^{-12}$. Using it up only after the signature
   check means forged junk that names a victim's pending ID can't burn it.
4. Audience is your entity ID and recipient your ACS URL; not expired (small skew); the
   assertion ID is not in the replay cache.

Why bind to the session: without it, mallory signs in to her own account, captures her own
valid response and auto-posts it from a page the victim visits (**login CSRF**, or response
injection). The victim is now signed in as mallory, and whatever they upload or type lands in
her account. IdP-initiated SSO has no `InResponseTo`, so it loses this defence and the
unsolicited-response one: disable it, or keep a strict replay cache and a confirmation step.
`federation.cpp` attacks both ACS implementations:

| Attack | `naive_acs` | `acs` |
|---|---|---|
| **Signature wrapping**: keep mallory's genuine signed assertion, put a forged CEO assertion first | logged in as acme's CEO | rejected: exactly one assertion allowed |
| **Another tenant's IdP** asserts `ceo@acme.com` (mallory-inc admins control their own IdP) | logged in as acme's CEO (linked by email) | a separate account in mallory-inc, email dropped as unverified |
| **Login CSRF**: mallory's own valid response, posted from the victim's browser | victim signed in as mallory | rejected: InResponseTo belongs to another browser session |
| Replay, wrong recipient, unsolicited (no or unknown `InResponseTo`) | **accepted** (it checks none of them) | rejected |
| Wrong audience, expired, tampered | rejected | rejected |

Somorovsky et al. (USENIX Security 2012) found signature-wrapping flaws in 11 of 14 SAML
frameworks they analysed: the verifier and the business logic read different parts of the
message. The fix is structural: use only the element that was verified.

**One IdP per tenant.** Route each login by **home-realm discovery**: email domain → tenant → its
IdP, using only domains the tenant has **verified** (a DNS TXT record you issued; `discover()`
ignores mallory-inc's unproven claim on `acme.com`). Key accounts by (tenant, IdP issuer,
subject), never by an email claim: a tenant's IdP is an authority only for that tenant. Let tenants
enforce SSO (no passwords for their domain) and keep a break-glass admin (an account for emergencies)
that does not depend on their IdP.

**Provisioning: JIT vs SCIM.** JIT creates the account at first sign-in from the assertion's
attributes; it never hears about leavers. SCIM 2.0 (RFC 7643/7644, 2015) lets the IdP push
create, update and `active: false` to your API. `lifecycle_simulation()`: 1,000 employees, 15%
annual attrition, 70% of them app users signing in on 60% of days, sessions that end after 30
days idle (leavers stop using the app, so a leaver's last session dies 30 days after their last
sign-in), 20% of app users holding a one-year personal API token; mean of 10 seeds. (We expect
$1{,}000 \times 0.15 \times 0.7 = 105$ leavers per year; these ten seeds gave a little fewer.)

| Mode | Leavers with accounts | Orphaned accounts | Still able to get in 1 h after leaving | Mean / worst access after leaving |
|---|---|---|---|---|
| JIT only | 97 | 97 | 97 (19 via API tokens) | 1,383 h / 8,696 h (the token's year) |
| SCIM push (≤ 40 min) | 98 | **0** | **0** | 0.3 h / 0.7 h |

Disabling the user in the IdP stops *new* sign-ins only: app sessions and API tokens minted earlier
live on. JIT is fine for creation; deprovisioning needs SCIM (or at least short sessions, API tokens
tied to the SSO identity and a nightly comparison with the IdP). Orphans also keep using paid
licences. The table is the *optimistic* JIT case: a leaver who keeps using a **sliding** session
(each request pushes the idle deadline out) never hits the idle timeout, so without SCIM their
access ends only at the session's **absolute maximum lifetime**. Always set one (e.g. 12 h to 7
days, then a fresh SSO round trip that the disabled IdP account fails); an idle timeout alone is not
a bound. **When not to:** consumer products use social login (OIDC) and self-service accounts; build
SAML, SCIM and per-tenant IdPs when enterprise customers ask, typically behind an identity broker
that speaks both protocols.

## 6. Service-to-service identity: mTLS, workload identity and zero trust

**The problem.** Inside the data center, service A calls service B. The old answer was "the
network is trusted": anything inside the firewall may call anything. One compromised host (a
vulnerable dependency, a phished laptop on the VPN) then reaches every service, which is how
breaches turn into catastrophes.

**Zero trust** (Google's **BeyondCorp**, case study 19.2): no request is trusted because of
*where* it comes from. Every request carries a verifiable identity of the *workload* (and of the
end user, when there is one), every hop authenticates and authorizes, and access decisions use
device and context, not network location.

**Workload identity.** Each workload gets a cryptographic identity, e.g. a SPIFFE ID
`spiffe://prod.example.com/ns/payments/sa/ledger`, delivered as a short-lived X.509 certificate
(an SVID) by a local agent that first *attests* what the workload is (which Kubernetes service
account, which VM image). Services then speak **mutual TLS**: both sides present certificates,
both verify the other against the trust domain's CA, and authorization policies name identities
("ledger may call payments-db; nothing else may"). A service mesh sidecar can do the handshakes
and rotation for you.

Certificates live **hours, not years** (a stolen key expires on its own); identity comes from
**attestation**, not a bootstrap secret on disk; every hop authorizes, so lateral movement needs a
new identity per hop; end-user context travels as a signed token, never a bare `X-User-Id` header.
**Cost:** handshakes (amortised by pooling, [`../networking/`](../networking/) section 4), a CA
that is now tier-0 (issue early, with lifetimes a few times the refresh interval), and a
migration with plaintext and mTLS side by side until every client is enrolled.

## 7. Authorization models: RBAC, ABAC, ReBAC, and where to enforce

**The problem.** Authentication tells you *who*; authorization decides *may they do this to that
object*. The OWASP API Security Top 10 (2023) ranks *Broken Object Level Authorization* first:
`GET /invoices/123` checks that the caller is logged in, not that invoice 123 is theirs.

| Model | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| ACL | list of (principal, permission) on each object | direct, easy to audit per object | no inheritance; huge for shared content | files, simple sharing |
| **RBAC** | users → roles → permissions | simple, auditable, maps to job functions | role explosion (`editor-eu-finance-q3`); no per-object relationships | internal tools, admin consoles, cloud IAM basics |
| **ABAC** | policy over attributes of user, resource, environment (`dept == resource.dept and time < 18:00`) | expressive, fine-grained, context-aware | hard to answer "who can access X?"; policies sprawl | regulated data, conditional access |
| **ReBAC** | permissions derived from a graph of relationships (owner of, member of, parent folder) | natural for sharing, groups, hierarchies; can answer reverse queries via Expand | needs a graph store and careful consistency (section 9) | collaboration products: docs, drives, repos |

**Policy engines** (OPA-style) evaluate declarative policy-as-code in a library or sidecar,
tested and reviewed like code: good for ABAC and infrastructure rules; ReBAC still needs the
relationship data, which is what Zanzibar-style services store.

**Where to enforce:**

| Layer | Good for | Not enough because |
|---|---|---|
| Edge / API gateway | authentication, coarse scopes ("has `invoices:read`"), rate limits | it does not know who owns invoice 123 |
| Service | per-object checks next to the business logic | every new endpoint must remember; one forgotten check is a leak |
| Data layer (RLS, tenant-scoped keys) | a backstop that holds even when code forgets (section 10) | coarse: tenant, not "shared with Bob" |

Use all three. Deny by default, check *every* object, return 404 rather than 403 when existence
itself is sensitive, and log decisions (section 16).

## 8. Zanzibar from scratch: relation tuples, rewrites, Check and Expand

**The problem.** Google's products each had their own ACL code and semantics, yet needed one
consistent answer across products at millions of checks per second (case study 19.1).

**Data model.** Everything is a **relation tuple** `object#relation@user`, where the user is a
user ID or a **userset** `object#relation`:

```
doc:readme#owner@user:alice
doc:readme#parent@folder:handbook          (an object: used for inheritance)
folder:handbook#viewer@group:eng#member    (a userset: every member of group:eng)
group:eng#member@group:sre#member          (nested groups)
group:sre#member@user:carol
```

A **namespace config** says how relations derive from each other (`DOCS_CONFIG` in
`zanzibar.hpp`, the paper's example; documents and folders use the same rules):

```cpp
inline const Relations SHARING = {
    {"owner", This()},
    {"editor", Union({This(), Computed("owner")})},           // owners can edit
    {"viewer", Union({This(), Computed("editor"),             // editors can view
                      TupleToUserset("parent", "viewer")})},  // viewers of my folder too
    {"parent", This()},
};
```

**Check** evaluates the rewrite tree for (object, relation, user): `This` reads tuples and follows
usersets, `Computed` re-checks another relation on the same object, `TupleToUserset` follows
`parent` to other objects. Each recursive sub-check is a **dispatch** (an RPC to another server in
production, where union branches run in parallel). `./run security/zanzibar_visual` prints
the walk for `check(doc:readme#viewer, user:carol)`: doc viewer → editor → owner (dead end) →
parent `folder:handbook#viewer` → `group:eng#member` → `group:sre#member` → tuple found: **6
dispatches**, and carol is named nowhere on the doc.

**Cycles.** Groups may contain each other. `_check` cuts a revisit of an (object, relation) on the
current path; a "no" produced by a cut is **tainted** (valid only on this path) and never cached,
since caching it would later deny a legitimate user. The check compares it with an independent
**brute-force least fixpoint** (start with nobody in any set, apply every rewrite to every object,
and repeat until no set grows any more) on 80 random worlds with cycles: **21,024 triples, 0
mismatches**. **Expand** (one level of the userset tree, expanded by the client to a fixpoint) and
snapshot reads at old versions match too.

**Fan-out and the two answers to it.** Nested groups make Check expensive: `fanout_experiment`
shares 50 docs with a root group that contains 3 subgroups per level:

| Depth | Groups | Dispatches, no cache | User not in tree | Cache, mean of 50 | Cache, warm | Leopard | Longest dispatch chain |
|---|---|---|---|---|---|---|---|
| 1 | 4 | 5 | 7 | 2.1 | 2.0 | 2 | 3 |
| 3 | 40 | 41 | 43 | 2.8 | 2.0 | 2 | 5 |
| 6 | 1,093 | 1,094 | 1,096 | 23.8 | 2.0 | 2 | 8 |

1. **The check cache**, keyed by (object, relation, user, snapshot): the first doc costs 1,094
   dispatches, the next 49 cost 2 each because `group:root#member@user` is cached. The paper also
   describes rounding evaluation snapshots to a coarse granularity so concurrent checks share
   cache entries, and a lock table that collapses concurrent identical requests (the cache
   stampede of [`../caching/`](../caching/)).
2. **The Leopard index** flattens nested groups offline into two set families: `MEMBER2GROUP(user)`
   (groups the user is directly in) and `GROUP2GROUP(group)` (all groups nested inside it, and the
   group itself). User $u$ is in group $g$, at *any* depth, exactly when the two sets share at least
   one group: $\text{MEMBER2GROUP}(u) \cap \text{GROUP2GROUP}(g) \neq \emptyset$ (the intersection
   is not empty). The check verifies it against Check on 2,376 questions. The real index is built
   from snapshots and kept fresh by an incremental layer reading the tuple change log.

![Check dispatches and latency vs group nesting depth](images/zanzibar_fanout.svg)

**What to look at:** left (log scale), without help every extra level triples the work. A tree of
depth $d$ has $1 + 3 + 9 + \dots + 3^d = (3^{d+1} - 1)/2$ groups; at depth 6 that is
$(3^7 - 1)/2 = 1{,}093$, plus one dispatch for the document: **1,094**. A user who is in no group at
all costs the same (1,096): a "deny" explores everything, so denials are the expensive case. The
cache brings *repeat* checks down to 2 (the circles on the Leopard line), but the mean over 50 docs
is still $(1{,}094 + 49 \times 2)/50 = 23.8$ because the first one is cold. Leopard is 2 at every
depth, cold or warm, for every user. Right, even with perfect parallel fan-out the latency is the
longest dispatch chain: depth + 2 hops, 8 ms at depth 6 at 1 ms per hop, vs 2 hops with the index.
Deep nesting is a latency problem, not just a cost one.

**Architecture.** Tuples in a replicated database with snapshot reads (Spanner), sharded by
object; servers fan sub-checks out to the owners of each piece; a watch API streams changes to
indexes. SpiceDB, OpenFGA and Airbnb's Himeji follow the model. **When not to use it:** a handful
of roles per tenant is RBAC in your own database, without a new tier-0 service.

## 9. The new-enemy problem and zookies

**The problem.** The paper's example: Alice removes Bob from a document's ACL, then Charlie adds
new content. If Bob's check runs on a replica that hasn't seen the removal, Bob reads content
added *after* he lost access. The content lives in the *application's* storage, so ordering inside
the ACL store alone can't help.

**The mechanism: zookies.** Saving content first does a content-change check at the latest
snapshot, which returns a **zookie** (an opaque version at least as new as every acknowledged ACL
change); the app stores it *with the content*. Reads of that content send the zookie, and
Zanzibar must evaluate at a snapshot **at least as fresh**: caught-up replicas answer, others
wait or forward. Checks without a zookie use stale, well-cached snapshots.

`new_enemy_simulation`: the ACL change commits at the leader. Each replica applies it after an
**exponentially distributed** lag: mostly short, sometimes long, and longer than $t$ with chance
$e^{-t/\mu}$ when the mean is $\mu$. Charlie saves content 0–100 ms after the change; Bob reads
0–100 ms after that:

| Mean replica lag | Violations without zookies | Checks that wait with zookies | Mean extra latency per check |
|---|---|---|---|
| 10 ms | 1.4% | 1.4% | 0.1 ms |
| 50 ms | 20.2% | 20.2% | 9.8 ms |
| 200 ms | 62.5% | 62.5% | 130 ms |
| 1 s | 91.5% | 91.5% | 937 ms |

**Why these numbers.** Bob sees stale data when the lag is longer than the two waits $t_1$ and $t_2$
together. The chance of that is $e^{-(t_1 + t_2)/\mu} = e^{-t_1/\mu} \times e^{-t_2/\mu}$, one
factor per wait. A wait is uniform on 0–100 ms, so the average of one factor is the area under its
curve divided by 100: $\frac{\mu}{100}(1 - e^{-100/\mu})$. The waits are independent, so the two
averages multiply:

```math
P(\text{violation}) = \left(\frac{\mu}{100}\left(1 - e^{-100/\mu}\right)\right)^2
```

At $\mu = 200$ ms: $2 \times (1 - e^{-0.5}) = 0.787$ and $0.787^2 = 0.619$, so 61.9% (simulated:
62.5%). An exponential lag has no memory: if it has already lasted a while, the rest is still $\mu$
on average. So a check that must wait waits 200 ms, and the mean over all checks is
$0.619 \times 200 = 124$ ms (simulated: 130 ms).

With zookies the violation rate is **0** in every row (the check: 0 of 1,000 at 200 ms lag, while
the stale-snapshot negative control violates in 63%).

![New-enemy violations vs replica lag, and the cost of zookies](images/new_enemy.svg)

**What to look at:** left, the violation rate tracks replica lag: at a 100 ms mean lag, 41% of reads
that follow an ACL change by under 200 ms leak; at 1 s, almost all do. The dotted line is the
formula above. The green line is 0 everywhere. Right, the price is paid only by checks whose zookie
is newer than their replica: the waiting fraction equals the violation rate it prevents, one for
one. The design lesson is that consistency here is *per request*: the client says how fresh is fresh
enough, rather than making every check strongly consistent (slow and uncacheable) or every check
stale (unsafe). The same idea appears as session tokens and "read your writes" in
[`../replication/`](../replication/) and as snapshot reads in [`../consensus/`](../consensus/).

**When not to bother:** ACLs and content in one strongly consistent database, checked in the
same transaction, are already ordered.

## 10. Multi-tenant isolation: tenant IDs everywhere, row-level security

**The problem.** In a pooled design ([`../architecture/`](../architecture/) section 9) every
tenant's rows share tables, so isolation is one `WHERE tenant_id = ?` that every query must get
right, forever. `rls.hpp` shows how to get it wrong, and how to get it right. Tenant `T0` asks for
`status = 'open' OR priority = 'high'`:

```
naive_concat   71 rows, other tenants' rows:  53 ['T1', 'T2', 'T3']
paren_concat   18 rows, other tenants' rows:   0 []
scoped_query   18 rows, other tenants' rows:   0 []
```

`"tenant_id = 'T0' AND " + filter` parses as `(tenant AND open) OR high`, because AND binds tighter
than OR, as × binds tighter than +: 2 × 3 + 4 is not 2 × (3 + 4). So every tenant's high-priority
rows leak (64 of 300 random filters in the check). Adding parentheses fixes precedence but not
composition by string: the filter `status = 'open') OR (status != 'nothing'` closes the parenthesis
and returns **all 120 rows, 93 foreign**. `scoped_query` parses the user's filter **on its own** (so
an unbalanced parenthesis is a syntax error, not an escape) and combines trees,
`both(equals("tenant_id", tenant), parse_filter(user_filter))`: identical to brute force on 300
random filters. This is the same lesson as parameterised SQL: never build a security predicate by
concatenating strings.

**The backstop: the table enforces it.** The worst leaks come from the code path someone added
later: a CSV export, an admin script, a new endpoint. `forgot_filter` leaks in 291 of 300 random
queries; after `Table::enable_rls()` (the analogue of PostgreSQL `CREATE POLICY ... USING
(tenant_id = current_setting('app.tenant'))` plus `ENABLE ROW LEVEL SECURITY`) the same code
leaks in **0 of 300**, because every scan applies the session's tenant. In PostgreSQL, superusers
and roles with `BYPASSRLS` skip policies, and so does the table owner unless you also
`FORCE ROW LEVEL SECURITY`: connect the application as a non-owner role. Set the tenant from the
authenticated token, never from a request parameter.

**Tenant context everywhere else:** in every cache key, queue partition, storage prefix and
search filter (a cache key without it is a cross-tenant leak); in every log line and trace;
per-tenant keys (section 12); per-tenant quotas against noisy neighbours
([`../reliability/`](../reliability/) sections 8–9); and IDOR tests (`get_by_id_unscoped` returns
T2's ticket to T0).

**When not to pool.** Regulated or very large tenants: a silo (dedicated database or account)
makes isolation a property of the infrastructure rather than of every query, at N times the
operational cost.

## 11. Cryptography for system designers: hash, MAC, signature, AEAD

You don't implement cryptography at work, but you choose it, and the choice has system-level
consequences:

| Primitive | Gives you | Key | Example | Typical mistake |
|---|---|---|---|---|
| Hash (SHA-256) | integrity against accidents; a fingerprint | none | content addressing, Merkle trees (section 16) | using it alone for passwords (section 2) or as a MAC |
| MAC (HMAC-SHA256) | integrity + authenticity between holders of a shared key | symmetric | webhooks, cursors, session cookies | `==` compare; one key everywhere |
| Signature (Ed25519, ECDSA, RSA-PSS) | anyone can verify, only the key holder can sign | key pair | JWTs across teams, software signing, CT logs | trusting the token's choice of algorithm (section 3) |
| AEAD (AES-GCM, ChaCha20-Poly1305) | confidentiality + integrity, plus authenticated context (AAD) | symmetric | data at rest, TLS records | nonce reuse; encrypting without authenticating |

**Why authenticated encryption, measured.** `envelope.hpp` builds a toy AEAD (an HMAC-SHA256
keystream XORed with the data, then an HMAC tag over AAD, nonce and ciphertext: encrypt-then-MAC)
and its broken variants:

- **Encryption without a MAC is malleable.** One flipped ciphertext byte turns `amount=100;to=alice`
  into `amount=900;to=alice`, silently. With the tag, **all 840 single-bit flips** (a 39-byte and a
  2-byte message, each with its 32-byte tag: $(39 + 32 + 2 + 32) \times 8 = 840$) and the wrong key,
  nonce and context are rejected.
- **Nonce reuse destroys a stream cipher.** The cipher XORs the plaintext with a keystream: compare
  bit by bit, equal bits give 0, different bits give 1. We write $c = p \oplus k$. The same key and
  nonce give the same $k$, and $k \oplus k$ is all zeros, so the key disappears from the XOR of two
  ciphertexts: $c_1 \oplus c_2 = p_1 \oplus p_2$. On 4 bits: $p_1 = 1010$, $p_2 = 0110$ and
  $k = 0111$ give $c_1 = 1101$ and $c_2 = 0001$; both XORs are 1100. Whoever knows $p_1$ can now
  read $p_2$ (the check recovers `salary=12000;name=bob`). AES-GCM fails the same way, and also
  loses its authentication key. With random 96-bit nonces, keep each key under roughly $2^{32}$
  messages (NIST SP 800-38D's guidance for random IVs), or use a key per object as envelope
  encryption does. The reason is the birthday problem: $n$ nonces form about $n^2/2$ pairs, and each
  pair is equal with chance $2^{-96}$. For $n = 2^{32}$ that is $2^{63} / 2^{96} = 2^{-33}$, about
  one in 9 billion.
- **AAD binds context.** The store seals each object with AAD `tenant/object-id`, so a ciphertext
  copied onto another tenant's row fails to decrypt instead of being served.

**TLS everywhere.** TLS 1.3 to the edge and mTLS inside (section 6); terminate as late as your
architecture allows, and treat every plaintext hop (load balancer → pod over "trusted" network)
as a finding. HSTS keeps browsers on HTTPS.

## 12. Encryption at rest: KMS, envelope encryption, rotation and crypto-shredding

**The problem.** Disks, snapshots and backups leave your control. Keys should live in an
HSM-backed **KMS** (small, audited, rate-limited), but you can't send terabytes through it.

```mermaid
flowchart LR
    APP["Service"] -->|"1 generate DEK locally<br/>2 AEAD-encrypt object"| BLOB[("Object store<br/>ciphertext + wrapped DEK")]
    APP -->|"3 wrap DEK<br/>(context = tenant/object)"| KMS["KMS / HSM<br/>root keys never leave"]
    KMS -->|"wrapped DEK"| APP
    TK["Tenant key<br/>(wrapped by root)"] -.->|"wraps object DEKs"| BLOB
    KMS -.->|"wraps tenant keys"| TK
```

**Envelope encryption.** Encrypt each object locally with a fresh **data encryption key** (DEK),
have the KMS **wrap** the DEK under a **key encryption key** (KEK) that never leaves it, and store
the wrapped DEK with the ciphertext. `EnvelopeStore` adds the multi-tenant level: root KEK (KMS) →
**tenant key** (stored wrapped) → object DEK. Both consequences are checked:

1. **Rotation re-wraps keys, not data.** `rotate_root` re-wraps 5 tenant keys (**320 bytes**),
   reads no object, leaves every ciphertext byte-identical, and the old root can then be destroyed
   with all 150 objects readable. One tenant-key rotation re-wraps its 30 DEKs (1,920 bytes).
2. **Crypto-shredding.** `shred_tenant` deletes one 64-byte wrapped key; the tenant's 30 objects
   become noise *including backup copies* (the check restores **0** with every remaining key)
   while 120 others still read. That is erasure for immutable stores (`KeyVault` in
   [`../architecture/`](../architecture/) section 5) and how "bring your own key" works.

![Bytes touched and wall-clock time of a key rotation](images/envelope_rotation.svg)

**What to look at:** left, re-encrypting grows with the data (red, read + write: 2 × 10^14 bytes at
100 TB), re-wrapping object DEKs with the object count (orange, 64 B per 1 MiB object: 6 GB,
~33,000× less), re-wrapping tenant keys is flat (green, 64 KB for 1,000 tenants); stars are the
measured toy store. Right, a model of 100 TB, which is 100 TB / 1 MiB = $9.5 \times 10^7$ objects.
Re-encrypting at 1 GB/s takes **28 h**. Re-wrapping every DEK *through the KMS* needs 2 calls per
DEK, and at an assumed 1,000 calls/s that takes **53 h**. (AWS KMS allows 5,500–100,000 symmetric
operations per second by default, depending on the region, but every service of the account shares
this quota, so a rotation job gets only a part of it.) Re-wrapping the DEKs locally under tenant
keys takes 1.6 min at an assumed 1 million wraps/s; re-wrapping only the tenant keys, 2 s.
Hierarchies keep the KMS off the per-object path.

**Real KMSs.** Managed KMSs (AWS KMS, Google Cloud KMS, Azure Key Vault) keep old versions of a
rotated key for decryption, so routine rotation re-wraps nothing; you re-wrap only to *retire* a
compromised version. Pass an **encryption context** (tenant, object ID) on every call: it binds
the wrapped key to its owner and appears in the KMS audit log. Cache unwrapped keys briefly (the
toy store calls the KMS on all 600 puts), and treat the KMS as tier-0. **When not to build your
own envelopes:** managed disk/bucket encryption already covers lost media.

## 13. Secrets management and the software supply chain

**Secrets** live in a secret manager, fetched with the workload's identity (section 6), never in
code, images or CI logs. Prefer **dynamic, short-lived credentials** (a database user minted per
deployment); rotate the rest on a schedule and after departures or incidents, with a dual-validity
window like `kid` rotation (section 3). Make them **detectable**: prefixed, checksummed formats
(`ghp_…`, `sk_live_…`) let scanners find leaks without false positives (case 19.7).

**Supply chain.** Builds run thousands of dependencies with the build's privileges. From cheapest:
lockfiles with hashes; fewer dependencies; an **SBOM** (SPDX, CycloneDX) per artifact to answer
"where do we run library X?" in minutes (Equifax, case 19.4); isolated, ephemeral, reproducible
builds; **signed artifacts** with provenance (Sigstore, SLSA) verified at deploy; and anomaly
watching, because the xz backdoor (case 19.8) shipped in official release tarballs.

## 14. Abuse at the edge: DDoS, bots and credential stuffing

**DDoS in layers.** Volumetric floods are absorbed by **anycast** and upstream scrubbing (you
can't buy enough servers to win); SYN floods by **SYN cookies** (state encoded in the sequence number,
nothing allocated until the handshake completes); L7 floods by **rate limits per
key/IP/fingerprint** ([`../reliability/`](../reliability/) section 8), caching, bot signals and
load shedding. The 2023 HTTP/2 "Rapid Reset" attack (open and cancel streams in a loop) peaked at
about 398 million requests/s by Google's report: limits must count *work*, not completed requests.

**Credential stuffing is not brute force.** Attackers replay (email, password) pairs leaked from
*other* sites, betting on reuse; each account is tried about once, from many IPs. `abuse.hpp`
simulates 60,000 leaked pairs (half for real accounts, 2% of those reusing the password: we expect
$60{,}000 \times 0.5 \times 0.02 = 600$ working pairs) fired at 50,000 accounts over 6 hours, alongside
normal logins. All parameters are modelling assumptions; the *relative* effects are the point:

| Defences (cumulative) | Compromised, 100-IP botnet | Compromised, 20,000 IPs | Legit users challenged (20,000 IPs) |
|---|---|---|---|
| none | 578 | 578 | 0 |
| per-account lockout (5 failures/h) | 578 | 578 | 0 |
| + per-IP limit (10 failures/h) | 61 | 578 | 0 |
| + breached-password check | 10 | 96 | 0 |
| + failure-ratio alarm → challenge | 4 | 32 | 1,323 |
| + MFA (50% enrolled) | 2 | 14 | 1,323 |

![Credential stuffing vs defence layers](images/credential_stuffing.svg)

**What to look at:** left, lockout equals "none" (578 = 578): one try per account never trips it; it
only lets attackers lock users out. The per-IP limit cuts a 100-IP botnet by 89%: 100 IPs × 10
failures × 6 hours = 6,000 of the 60,000 tries get through. It does *nothing* against 20,000 IPs,
which need only 3 tries each. The breach check removes reusable credentials before the attack (5,412
forced resets, common passwords included). The site-wide share of failed logins is the strong
signal: about 7% normally (8 of 100 people mistype once), over 30% during the attack. It turns on
challenges for logins from unrecognised devices. Right, the price: every attempt that reaches the
password check costs a slow hash (60,000 × 0.375 s ≈ 6 CPU-hours here), and 1,323 legitimate users
on new devices see a challenge. Each layer is a trade between attacker cost and user friction.

**k-anonymity breach checks.** To check a password against a corpus of on the order of $10^9$
leaked hashes without sending it anywhere, the client sends only the first 5 hex characters of
its SHA-1 (20 bits); the server returns all suffixes in that bucket and the client compares
locally (the Pwned Passwords range API design). With $10^9$ hashes over $16^5 = 1{,}048{,}576$
buckets each response holds ~954 suffixes. So the server learns 20 bits of the hash: enough to narrow
$10^9$ leaked passwords down to about 954, not enough to say which one, or whether it is any of them.
That is **k-anonymity**: every query fits at least $k$ leaked passwords, so it points to no single one.
`is_breached` agrees with brute-force membership on 2,000 queries, and the server's log holds only
5-character prefixes.

## 15. SSRF, input validation and replay protection

**SSRF.** Any feature where *your server fetches a URL the user supplies* (webhooks, link
previews, image import, PDF rendering) lets an attacker make requests from inside your network:
to admin ports, internal services, and the cloud **instance metadata service** at
`169.254.169.254`, which hands out the instance role's credentials (case study 19.3). Defences:
send all user-directed fetches through an **egress proxy** that resolves DNS itself and refuses
private, loopback and link-local ranges *after* resolution and on every redirect (attackers use
DNS names that resolve to internal IPs, and DNS rebinding); require **IMDSv2** (a session token
obtained with a `PUT`, a token response with a low IP hop limit, and requests carrying
`X-Forwarded-For` rejected, so a simple GET-forwarding SSRF can't reach it); give
instance roles least privilege so stolen credentials read little.

**Input validation.** Allowlist schemas at the trust boundary; reject rather than "fix"; keep data
and code apart (bound parameters, auto-escaping templates, no shell strings, no untrusted
deserialisation). Section 10 is the same rule for a tenant predicate.

**Browser-facing surfaces.** Cookie sessions invite **CSRF** (another site's form rides the
user's cookie): `SameSite=Lax` or `Strict` cookies plus a per-session anti-CSRF token on
state-changing requests, and never mutate on `GET`. **XSS** turns any script injection into the
user's session: context-aware output encoding, a strict **Content-Security-Policy**, and
`HttpOnly` cookies so injected script can't read the session. **CORS** relaxes the same-origin
policy for reads; it is not an authentication mechanism, and a reflected `Origin` with
`Access-Control-Allow-Credentials: true` hands your API to every site. Bearer tokens in headers
avoid CSRF but sit within reach of XSS if stored in `localStorage`: the cookie vs token choice of
section 3 is also a browser-threat choice.

**Replay protection.** A signed request captured in transit is still validly signed. Sign a
**timestamp and a nonce** with the body and accept each nonce once within a window
(`ReplayGuard`): requests older than the window fail on the timestamp, so a nonce can be forgotten
one window after its timestamp. With honest clocks that is one window after the request; a timestamp
may lie up to one window in the future, so the worst case is two, and memory is at most
rate × 2 × window. The check sends 3,000 requests at 2/s with 10% replays and 5% stale or future
timestamps: every replay and stale request rejected, all 2,556 fresh ones accepted. About 1.7 fresh
requests per second × 300 s = 510 nonces should be held; the peak was 537. Webhook signatures
([`../api_design/`](../api_design/) section 7) apply this on the receiving side (a timestamp
inside the signed payload, a 300 s tolerance, dedupe by event ID); idempotency keys (its
section 3) use the same remember-it-once store, but to make *honest* retries safe rather than to
stop an attacker.

## 16. Audit logs and transparency: hash chains and Merkle trees

**The problem.** After an incident the audit log answers who did what, when; so an intruder or a
careless admin edits it. Make edits **detectable** and, ideally, verifiable by outsiders.

**Hash chain:** $h_i = H(h_{i-1} \Vert e_i)$: the hash $H$ (SHA-256) of the previous hash followed by
the entry $e_i$ ($\Vert$ joins two byte strings; $h_0$ is 32 zero bytes). The last hash, the
**head**, commits to the whole history: the check catches all **88 single edits, deletions and
swaps** in a 30-entry log (30 edits + 29 deletions + 29 swaps of neighbours). Its blind spot is the
tail: truncating to 20 entries passes chain-only verification (a negative control) and is caught
only by comparing with a head **anchored elsewhere** (published, signed, sent to another system).
Verifying one entry costs O(n).

**Merkle tree (RFC 6962):** a leaf is $H(\texttt{0x00} \Vert d)$ for the entry $d$, and an inner node
is $H(\texttt{0x01} \Vert l \Vert r)$ for its two children $l$ and $r$. The tree splits at the largest
power of two below n. Four entries give this tree:

```
              root = H(01 | A | B)
             /                    \
   A = H(01 | a1 | a2)     B = H(01 | a3 | a4)
      /        \              /        \
     a1        a2            a3        a4          a3 = H(00 | entry 3), and so on
```

To prove that entry 3 is in the log you send a4 and A, and nothing else: the verifier hashes entry 3
to a3, computes B from a3 and a4, then the root from A and B, and compares it with the published
root. Two logarithmic proofs make the log auditable without downloading it:

- **inclusion**: "entry i is in the tree with root R": the sibling hashes up the path. For 1,000
  entries, **10 hashes (320 bytes)** at most.
- **consistency**: "the size-m tree is a prefix of the size-n tree": proves the log is append-only.
  600 → 1,000 entries: **8 hashes**; a log rewritten at entry 123 fails.

The check builds every proof for every $m \le n \le 64$ (1 + 2 + ... + 64 = 64 × 65 / 2 = 2,080 of
each), verifies them with RFC 9162's algorithms, rejects forged and misplaced leaves and 404 of 404
rewritten histories, and compares roots with a direct recursive implementation. The prefixes matter:
without them a 2-leaf "tree" whose leaves are the concatenated child hashes has the **same root** as
the real 4-leaf tree (`second_preimage_demo`), so an attacker proves inclusion of an entry that was
never logged.

![Merkle proof size vs log size, compared with a hash chain](images/merkle_proofs.svg)

**What to look at:** left, the longest inclusion proof has exactly $\lceil \log_2 n \rceil$ hashes
($\log_2 n$ rounded up: how often you can halve n until one entry is left), and the longest
consistency proof at most one more: 17 and 18 hashes at ~90,000 entries. Some proofs are shorter: in
a log of 1,000 entries the last 8 need only 8 hashes. Right, to audit one entry of a
10-billion-entry log a chain verifier re-hashes ~320 GB of hashes, a Merkle verifier fetches about 1
KB. That gap is what makes **Certificate Transparency** (case 19.5) possible: browsers and monitors
check that a certificate is logged and that logs never rewrite history. The same structure underlies
Sigstore's Rekor log, Google's Trillian, and key-transparency systems.

**Operating it.** Log security events (logins, permission changes, key use, exports, admin
actions) with actor, target, tenant, request ID and outcome, ship them off-host to an append-only
store in another account, anchor the head, and never log secrets or full tokens.

## 17. Privacy by design: minimise, expire, erase, localise

- **Minimise.** Data you never collect can't leak. Store a hash or token instead of the raw
  value when you only need equality (with a keyed HMAC, since phone numbers are guessable), and
  keep PII in a few well-guarded stores referenced by ID.
- **Retention.** Every dataset gets a TTL tied to its purpose, enforced by the system (object
  lifecycle rules, partition drops), including logs, traces, analytics copies and backups.
- **Erasure** (GDPR Article 17; requests generally answered within a month). The hard part is
  the copies: caches, search indexes, warehouses, event logs and backups. Keep a data map of where
  each field flows; delete through the primary store and propagate deletions as events; for
  immutable stores, **crypto-shred** per-subject or per-tenant keys (section 12).
- **Residency.** Some data must stay in a region: partition by home region and keep the data
  plane regional, letting only non-personal metadata cross
  ([`../architecture/`](../architecture/) section 11).
- **Access.** Just-in-time, approved and logged (section 16); analysts get pseudonymised data.

## 18. When the security plane fails

**The problem.** The IdP, the authorization service, the KMS and the CA sit on (almost) every
request, so your service is up only when they are up too: your availability can never be higher than
theirs. On 14 December 2020 an automated quota system cut the capacity of Google's central User ID
Service (a migration had left it reporting its usage as 0); for 47 minutes Google could not verify
that requests were authenticated and served errors on virtually all authenticated traffic. On 15
March 2021 Azure AD's key-rotation automation removed a signing key that was still in use from the
published metadata, and applications that refreshed their metadata stopped trusting tokens signed
with it (case 19.9). Every security dependency needs an answer to "what does each request do while
you are down, and what does that answer cost in security?"

| Action | Dependency down | Do | Price |
|---|---|---|---|
| Verify an access token | IdP / JWKS endpoint | keep verifying with cached keys (stale-if-error) | a removed key is honoured until the cache ages out |
| Interactive sign-in | IdP | fail closed; long-lived sessions keep working | new logins wait |
| Read something the user could read a minute ago | authorization service | cached decisions with bounded staleness | a revocation lags by TTL + stale |
| Change permissions, pay out, export, delete | authorization service | fail closed | the action waits |
| Decrypt data | KMS | cached unwrapped DEKs, bounded age | crypto-shredding lags by the cache age |
| Rate limits, bot scoring | limiter, scoring service | fail open to a local, coarser limit, with an alarm | some abuse gets through |
| Write the audit record of a privileged action | audit pipeline | buffer locally, block the action when the buffer fills | privileged actions stop |
| Renew a workload certificate | CA | keep the current certificate; renew early | lifetime is the outage budget |

`degraded.hpp` measures each row's mechanism:

- **JWKS outage, 6 hours** (a verifier at 0.05 requests/s, 1% forged tokens): fetching keys per
  request and failing closed rejects **1,051 of 1,051** legitimate requests; failing **open**
  rejects none and **accepts 15 forgeries** (the negative control); a 1-hour cache rejects 958; a
  1-hour cache with a 24-hour stale-if-error window rejects **0** and accepts no forgery. Why 958: on
  average a cached copy is half a TTL old when an outage starts (the simulation uses exactly this
  case), so a plain cache helps only for the other half, here 30 minutes. The remaining 5.5 of the 6
  hours fail, and 5.5/6 of 1,051 is 963.
- **The price is bounded staleness.** A permission revoked while the source is up is honoured for
  at most the TTL (measured worst: 55 s for a 60-s TTL); while the source is down, for at most TTL +
  stale (3,658 s for 60 s + 3,600 s). Choose the window per action: hours for public keys, minutes
  for read decisions, zero for revocation-sensitive writes.
- **Key rollover** (verifiers cache the JWKS for 1 hour, tokens live 1 hour): signing with a new
  key the moment it is published rejects 423 valid tokens; refetching on an unknown `kid` (rate
  limited) or publishing 60 minutes ahead rejects 0; unpublishing the old key 10 minutes after the
  switch rejects 296, the shape of the Azure AD incident. The rule: publish at least one cache
  lifetime ahead, and keep the old key published for at least the token lifetime after its last
  use (the check verifies exactly this boundary on 18 combinations).
- **KMS outage, 4 hours** (5 reads/s over 2,000 objects with Zipf popularity: the r-th most popular
  object is read about 1/r as often as the first): a 5-minute DEK cache serves 0.9% of reads, a 1-hour
  cache 12.4%, a 5-minute cache with 6 hours of stale-if-error 99.8%, and every crypto-shred or key
  revocation then lags by up to TTL + stale. The half-a-TTL rule explains the small numbers: 2.5
  minutes of 4 hours are 1.0%, 30 minutes are 12.5%.
- **CA outage vs certificate lifetime**: certificates live for a time $L$ and are renewed at age
  $rL$, for example $r = 1/2$. At any moment their ages are spread evenly from 0 to $rL$, so the
  time they have left is spread evenly from $(1-r)L$ to $L$, a range of length $rL$. An outage of
  length $D$ kills the certificates that have less than $D$ left. Their share of the fleet is

  $$\min\left(1, \frac{\max(0, D - (1-r)L)}{rL}\right)$$

  (the simulation matches within 0.009). With 1-hour certificates renewed at 30 minutes, an outage
  of 45 minutes expires $(45 - 30)/30 = 50$% of them, and one of 60 minutes or more all of them.
  Renewing at half-life, 1-hour certificates survive a 30-minute CA outage, 24-hour ones 12 hours,
  90-day web certificates 45 days: short lifetimes shrink a stolen key's value and make the CA a
  tier-0, multi-region service.

![Token verification and certificates during security-plane outages](images/security_plane.svg)

**What to look at:** left, the share of legitimate requests rejected during a JWKS outage. Without a
cache (red) every request fails from the first second; a 1-hour TTL (orange) only delays the cliff
by what is left of its TTL; stale-if-error (green) is flat at 0 until TTL + stale runs out (the
dotted line, ~24.5 h), then degrades. Right, the CA outage a fleet survives is $(1-r)L$: lines are
the formula, circles a simulated fleet of 5,000 certificates. The 1-hour line is SPIRE's default
X.509-SVID lifetime and the 24-hour line Istio's default workload certificate, so renewing at
half-life (the SPIRE agent's default) a SPIRE fleet rides out a 30-minute CA outage and an
Istio mesh 12 hours.

**Make the plane itself resilient.** Replicate authorization data per region and serve checks
locally; run a backup path for token issuance (Microsoft started building one for Azure AD after a
2020 outage); keep break-glass credentials that do not depend on the IdP, stored offline and
alarmed on use; and rehearse each dependency's failure in game days, measuring which requests fail.
**When not to serve stale:** revocation-critical actions (disabling a compromised account, moving
money): fail closed and say so.

## 19. Case studies

### 19.1 Google Zanzibar: one authorization system for every product

- **Context:** authorization for Calendar, Cloud, Drive, Maps, Photos, YouTube and more; the
  paper reports trillions of tuples, millions of checks/s, p95 under 10 ms and over 99.999%
  availability across 3 years.
- **Problem:** per-product ACL systems with inconsistent semantics, and correctness under
  replication (the new-enemy problem) at global scale.
- **What they did:** relation tuples and userset rewrites (section 8, `zanzibar.hpp`), Spanner
  snapshot reads with **zookies** (section 9), distributed caching, the **Leopard** index.
- **Trade-off / what it cost:** a tier-0 service on every request path; clients store zookies;
  deep nesting needs a separate index.
- **Lesson for your interviews:** "Sharing is a graph: tuples, rewrites, and checks at a
  snapshot at least as fresh as the content's zookie."
- **Source:** Pang et al., *Zanzibar: Google's Consistent, Global Authorization System*,
  USENIX ATC 2019.

### 19.2 Google BeyondCorp: no trusted network

- **Context:** employee access to Google's internal applications.
- **Problem:** a perimeter trusts everything inside it; one compromised machine reaches all.
- **What they did:** device inventory and device certificates, an access proxy in front of
  every internal app, per-request decisions from user, device state and context; users moved
  gradually to an unprivileged network (section 6).
- **Trade-off / what it cost:** years of migration; the proxy and policy engine become critical.
- **Lesson for your interviews:** "Network location is not identity: authenticate and authorize
  every request at every hop."
- **Source:** Ward and Beyer, *BeyondCorp: A New Approach to Enterprise Security*, ;login:
  (USENIX), December 2014, and the follow-up BeyondCorp papers.

### 19.3 Breach: Capital One 2019, SSRF to the metadata service

- **Context:** a bank running applications on AWS EC2 with data in S3.
- **Problem:** per the public criminal complaint, a misconfigured web application firewall let
  the attacker make the server fetch instance-role credentials from the EC2 metadata service and
  copy S3 data on about 100 million people in the US and 6 million in Canada; the OCC later
  fined the bank \$80 million.
- **What they did:** AWS released **IMDSv2** (session tokens, hop limits) in November 2019, widely
  seen as the answer to this attack class (section 15).
- **Trade-off / what it cost:** IMDSv2 migrations across SDKs and containers; ongoing IAM work.
- **Lesson for your interviews:** "Server-side URL fetches go through an egress proxy that blocks
  internal and metadata addresses; instance roles get least privilege."
- **Source:** US v. Thompson criminal complaint (2019); Capital One statements (July 2019); OCC
  enforcement action (2020); AWS IMDSv2 announcement (November 2019).

### 19.4 Breach: Equifax 2017, an unpatched framework and a blind monitor

- **Context:** a credit bureau's dispute portal built on Apache Struts.
- **Problem:** CVE-2017-5638 was fixed in March 2017; the portal stayed unpatched, attackers got
  in from May and took data on about 147 million people. GAO and House Oversight reports describe
  an asset inventory that missed Struts and an expired certificate that left a traffic-inspection
  device blind to the exfiltration for months.
- **What they did:** patched, replaced tooling and leadership; settled with US regulators for up
  to about \$700 million (2019).
- **Trade-off / what it cost:** skipped hygiene cost far more than the hygiene.
- **Lesson for your interviews:** "Inventory and SBOMs find every copy of a vulnerable library in
  hours, and monitoring alerts when it goes blind."
- **Source:** US GAO-18-559 (2018); House Committee on Oversight report (December 2018).

### 19.5 Certificate Transparency: Merkle logs for the web PKI

- **Context:** hundreds of certificate authorities can each issue for any domain.
- **Problem:** misissued certificates (the 2011 DigiNotar compromise) could be used silently.
- **What they did:** public append-only **Merkle logs** (RFC 6962, 2013; RFC 9162, 2021): CAs
  log certificates and get signed timestamps, Chrome requires them for certificates issued since
  2018, monitors watch their domains and auditors check inclusion and consistency proofs
  (section 16, `audit_log.hpp`). Logs helped expose Symantec's unauthorized google.com test
  certificates in 2015.
- **Trade-off / what it cost:** log operators to run; every certificate (and hostname) public.
- **Lesson for your interviews:** "When a party must be trusted, make its actions auditable: an
  append-only Merkle log with inclusion and consistency proofs."
- **Source:** RFC 6962 (Laurie, Langley, Kasper, 2013); RFC 9162 (2021);
  certificate.transparency.dev.

### 19.6 Incident: Cloudbleed (Cloudflare, 2017)

- **Context:** an edge proxy rewriting HTML for a large share of the web.
- **Problem:** Project Zero's Tavis Ormandy found responses containing other customers' memory
  (cookies, tokens): an HTML parser's end-of-buffer check missed a pointer that jumped past the
  end, reachable once features using a new parser were enabled. Cloudflare estimated about 1 in
  3.3 million requests leaked at peak; search engines had cached some pages.
- **What they did:** killed the features globally within hours, fixed the parser, purged search
  caches with the search engines, published a detailed report.
- **Trade-off / what it cost:** in a shared multi-tenant process one memory-safety bug crosses
  tenant boundaries.
- **Lesson for your interviews:** "Multi-tenant hot paths need memory-safe code, per-feature
  kill switches and a plan to rotate customer secrets."
- **Source:** John Graham-Cumming, *Incident report on memory leak caused by Cloudflare parser
  bug*, Cloudflare blog, February 2017.

### 19.7 GitHub: token formats built for secret scanning

- **Context:** credentials pushed to public repositories are found by attackers within minutes.
- **Problem:** opaque 40-hex tokens look like any hash: scanners miss them or drown in noise.
- **What they did:** in 2021, identifiable prefixes (`ghp_`, `gho_`, …) with a checksum, so
  scanners find tokens with near-zero false positives; partner providers are notified when their
  keys appear in public code; push protection blocks pushes containing secrets (section 13).
- **Trade-off / what it cost:** a token-format migration for every integration.
- **Lesson for your interviews:** "Design secrets to be detectable: prefix, checksum, and a
  revocation endpoint a scanner can call."
- **Source:** *Behind GitHub's new authentication token formats*, GitHub Blog, April 2021;
  GitHub Docs, *About secret scanning*.

### 19.8 Supply chain: the xz utils backdoor (2024)

- **Context:** liblzma, present in most Linux distributions and loaded by some distributions'
  sshd builds through libsystemd.
- **Problem:** a contributor persona spent about two years earning maintainer trust, then
  shipped 5.6.0 and 5.6.1 whose *release tarballs* (not the git repository) injected a backdoor
  into sshd authentication (CVE-2024-3094).
- **What they did:** Andres Freund noticed sshd logins using more CPU and taking about half a
  second longer, traced it to liblzma and disclosed it in March 2024; distributions reverted,
  mostly before stable releases shipped it.
- **Trade-off / what it cost:** trust in signed, official artifacts.
- **Lesson for your interviews:** "Build from source reproducibly with provenance, minimise
  dependencies, and treat performance anomalies as security signals."
- **Source:** Andres Freund, oss-security mailing list, March 29, 2024; CVE-2024-3094.

### 19.9 Outage: Azure AD, March 2021, a signing key removed while still in use

- **Context:** Azure AD signs tokens for Microsoft's own services and for third-party applications;
  relying parties fetch its public signing keys from published OpenID metadata and rotate with it.
- **Problem:** per Microsoft's preliminary root-cause analysis, automation that removes unused
  signing keys on a schedule ignored a "retain" flag set on one key during a cross-cloud
  migration, and removed it. From about 19:00 UTC on 15 March, applications that picked up the new
  metadata stopped trusting tokens signed with that key; users could not reach applications that
  depend on Azure AD, and some customers saw errors until 09:25 UTC the next day.
- **What they did:** rolled the key metadata back to its prior state at 21:05 UTC; applications then
  had to refresh their cached metadata, so recovery times varied by implementation, and a subset of
  Storage resources needed a pushed update to invalidate cached entries (mitigated at 09:25 UTC).
  A backup authentication system Microsoft had started after a September 2020 outage did not help,
  because it covered token issuance, not validation (section 18).
- **Trade-off / what it cost:** routine key hygiene (removing old keys) became a global outage;
  every relying party's metadata cache turned one bad publish into hours of recovery.
- **Lesson for your interviews:** "Key rotation is a distributed protocol: publish new keys a cache
  lifetime ahead, unpublish old ones only after every token they signed has expired, and make
  removal a guarded, staged change like any deploy."
- **Source:** Microsoft Azure status history, preliminary RCA for the Azure Active Directory
  authentication errors of 15–16 March 2021.

## 20. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Authentication | "hash with bcrypt, use JWT" | slow hash parameters, rehash path, short access + rotated refresh tokens, MFA | phishing-resistant MFA and passkeys as the roadmap; one identity provider and token format for every product; login capacity planned with the hash cost |
| Authorization | role checks in handlers | per-object checks, RLS backstop, a policy library | a shared authorization service (Zanzibar-style) with consistency semantics, ownership, latency SLOs and a migration plan per product |
| Secrets and keys | "store keys in KMS" | envelope encryption, rotation runbooks, secret scanning | key hierarchy designed for rotation and crypto-shredding; no long-lived credentials anywhere |
| Blast radius | "we have a firewall" | mTLS, least-privilege roles, tenant scoping | zero trust, cells and per-tenant keys sized so the worst single compromise is bounded, with an estimate |
| Operability | audit logging exists | tamper-evident, off-host logs; detections on failure ratios | incident playbooks for key compromise and mass session revocation, exercised |
| Enterprise identity | "we support SSO" | SAML/OIDC per tenant, strict ACS checks, SCIM deprovisioning | identity broker, tenant-scoped trust (verified domains), lifecycle SLAs ("access ends within an hour of termination") sold to customers |
| Security-plane failure | "the IdP is highly available" | caches with stale-if-error, staged key rotation | a fail-open/closed decision and a staleness budget per action, game-day tested; break-glass paths outside the IdP |

- **The question behind "how do you secure it?"** is "where are the trust boundaries and what is
  the blast radius of each compromise?". Draw them, then name the control at each boundary.
- **Security has a capacity cost.** 1,000 logins/s at 600k PBKDF2 iterations is ~375 cores; a
  1-minute token TTL is 166,667 refreshes/s per 10 million sessions. Price controls, then choose.
- **Design for revocation and rotation on day one.** Every credential answers "how do we rotate
  it with zero downtime, how fast can we revoke it everywhere?"; retrofitting `kid`s and key
  versions into a million clients takes years.
- **Prefer mechanisms that fail safe when code forgets.** RLS, deny-by-default policies, egress
  proxies and pinned algorithms hold when the next engineer forgets; code reviews don't.
- **Consistency is a security property.** Stale authorization data is a vulnerability (the new
  enemy, section 9); a revoked token valid for an hour is a policy choice: make it explicit.
- **How it ages.** Hash parameters weaken yearly (store them with the hash); algorithms get
  replaced (versioned formats, a post-quantum plan); central identity and authorization pay off
  more as services multiply.
- **The security plane is a dependency like any other.** Its availability caps the product's
  (Google's 47-minute User ID outage in 2020 took down nearly every authenticated service), so
  decide per action between fail closed and bounded staleness, and write the staleness budget
  down: it is also the delay before a revocation takes effect.
- **Org.** Security is owned by platform teams that make the secure path the easy path (paved
  roads, shared libraries, scanners in CI), not by review queues.

## 21. Practical tips, debugging and common interview mistakes

- **"Users get logged out randomly after a deploy."** Key rotation without a grace window, clock
  skew beyond `nbf`/`exp` leeway, or refresh-token reuse detection firing on benign retries
  (section 4).
- **"Login p99 jumped and CPU is pegged."** A credential-stuffing wave hitting the slow hash:
  check the failure ratio and unknown-user rate; rate-limit before hashing (section 14).
- **"A customer saw another customer's data."** Look for a cache key without the tenant, a query
  path without the tenant filter, a string-built predicate (section 10), or object IDs fetched
  without an ownership check.
- **"Permission removed but the user still has access."** A cached check, a long-lived token, or
  a stale replica: which one tells you whether you need a TTL, a denylist or zookies.
- **"Our scanner found a key in a public repo."** Revoke first, then rotate, then search logs for
  use; deleting the commit is not revocation.

Interview mistakes: "we'll use HTTPS" as the whole answer; JWTs with no revocation story;
authorization only at the gateway; one database credential for everything; no abuse limits on
public endpoints; SHA-256 passwords; no audit log, key rotation or tenant isolation.

## 22. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] Why salt password hashes, and why does a salt not need to be secret?
   <details><summary>Answer</summary>

   Equal passwords hash differently and precomputed tables die, so the attacker pays per (user,
   word), not per word: 150 vs 9,724 hashes for 120 users in the check. Its job is uniqueness,
   not secrecy (a pepper is the secret layer).

   **Follow-up:** The database and the app servers are both compromised. What does a pepper buy
   now? — Nothing against an attacker who can read the pepper from the app's memory or call the
   keyed hash as the app does; a pepper helps when the table leaks without the key (a backup, an
   injection). The slow hash stays the main defence.

   </details>

2. [Staff] Estimate how long one GPU needs to crack an 8-character random printable password
   hashed with PBKDF2-HMAC-SHA256 at 600,000 iterations.
   <details><summary>Answer</summary>

   $10^{10}$ / (2 × 600,000) ≈ 8,300 guesses/s; $2^{51.56} \approx 3.3 \times 10^{15}$ expected
   guesses → $4 \times 10^{11}$ s ≈ 12,600 years (13 with 1,000 GPUs). A breached password: ~1 min.

   **Follow-up:** The attacker rents 10,000 GPUs for a month. Which passwords fall? — A month has
   $2.6 \times 10^6$ s, so $10^4 \times 8{,}300 \times 2.6 \times 10^6 \approx 2 \times 10^{14}$
   guesses, about $2^{47.6}$. If all GPUs work on ONE hash, passwords of up to ~48 bits fall on
   average: 8 random lowercase letters (37.6 bits) do, 8 random printable characters (52.6 bits)
   mostly survive. Salted hashes must be attacked one at a time, so for a table of a million users
   divide the guesses by a million: about $2^{27.7}$ per user, enough for breach-list passwords
   only.

   </details>

3. [Senior] Why Argon2id or scrypt over PBKDF2?
   <details><summary>Answer</summary>

   Memory hardness caps GPU parallelism by memory (24 GiB / 19 MiB ≈ 1,300 guesses) instead of
   cores; PBKDF2 needs no memory. Use PBKDF2 where FIPS requires it.

   **Follow-up:** Login p99 is 400 ms because of Argon2id. Product wants it faster. — Tune to
   the OWASP floor, hash on a dedicated pool, and cut the number of logins instead of the cost
   per login (longer sessions, passkeys). Lowering parameters below policy moves cost from you
   to every user whose hash leaks.

   </details>

4. [Staff] How do you raise the work factor for 100 million existing users?
   <details><summary>Answer</summary>

   Parameters stored with each hash; rehash on next login; wrap dormant rows offline
   (`PBKDF2(old_hash)`); track rows per format and retire the old verifier at zero.

   **Follow-up:** 30% of users never log in again and their hashes are SHA-1. — Wrap them
   offline now (`PBKDF2(SHA1(pw))`) so the whole table is uniformly slow; after a fixed period
   force a password reset on still-wrapped rows and delete the legacy verifier.

   </details>

5. [Senior] Session cookie vs JWT: when each?
   <details><summary>Answer</summary>

   Session cookie: one backend, instant revocation. JWT: many services or organisations verify
   without calling home. Hybrid: 5–15 minute JWTs plus a rotated server-side refresh token.

   **Follow-up:** Your JWT has grown to 6 KB of permission claims. — Headers that size hit proxy
   limits and cost bandwidth on every call. Keep coarse scopes in the token and resolve
   fine-grained permissions server-side (an authorization service, section 8), or exchange an
   opaque edge token for an internal JWT.

   </details>

6. [Staff] A user is fired. How long can their 1-hour access token still be used, and what can
   you do?
   <details><summary>Answer</summary>

   Up to 60 minutes, 30 on average. Revoke the refresh family; check a denylist on sensitive
   services (size ≈ revocations/s × TTL); or shorten the TTL and pay in refresh load.

   **Follow-up:** The denylist service is down. — High-value actions fail closed on it; reads
   use a cached denylist with a short staleness bound (section 18). Either way, write down how
   long a revoked token may still work.

   </details>

7. [Senior] List what a JWT verifier must check, in order.
   <details><summary>Answer</summary>

   Key by `kid` from your own keyring; algorithm from the key, not the header; constant-time
   signature check; then `iss`, `aud`, `exp`, `nbf` with small leeway; then scopes.

   **Follow-up:** Some verifiers' clocks are 2 minutes off. — A 30-s leeway is not enough: valid
   tokens look expired or not yet valid. Fix time sync (it is a security dependency), keep
   leeway small, and alert on `exp`/`nbf` rejections per host.

   </details>

8. [Senior] Explain the RS256/HS256 key-confusion attack.
   <details><summary>Answer</summary>

   The attacker sets `alg: HS256` and HMACs the token with the server's public RSA key bytes; a
   verifier that takes the algorithm from the header computes the same HMAC and accepts. Pin
   the algorithm per key.

   **Follow-up:** Your JOSE library takes an allowlist `["RS256", "HS256"]`. Safe? — Not if one
   key can be used under both: the attacker still picks HS256 with the public key. Bind each key
   to exactly one algorithm (as `Key::alg` does) and select the key by `kid` from your own
   keyring.

   </details>

9. [Staff] What do refresh-token rotation and reuse detection buy, and what is the failure mode?
   <details><summary>Answer</summary>

   Single-use refresh tokens; a reused one revokes the family (thief access 168 h → 0.6 h mean
   in the simulation). Failure modes: benign reuse after a lost response (allow a short grace),
   and detection waits for the victim's next refresh (worst case 16 h).

   **Follow-up:** Mobile clients on flaky networks trip reuse detection daily. — Allow a few
   seconds of grace in which a retried refresh gets the same successor (exercise 6), and track
   false family revocations as an SLI.

   </details>

10. [Senior] Access token vs ID token vs refresh token in OIDC?
    <details><summary>Answer</summary>

    ID token: for the client (`aud` = client), who logged in. Access token: for resource
    servers, scoped. Refresh token: only to the authorization server.

    **Follow-up:** A frontend sends the ID token to your API as a bearer token. — Its `aud` is
    the client, so a correct API rejects it. Accepting it lets anyone holding an ID token for
    any client call you; APIs accept only access tokens minted for them.

    </details>

11. [Senior] What does PKCE protect against?
    <details><summary>Answer</summary>

    A stolen authorization code: the client sends SHA-256(code_verifier) first and the verifier
    at redemption, so the code alone is useless. Use it for every client.

    **Follow-up:** Why not keep a client secret in the mobile app instead? — Anything shipped in
    an app binary is public. PKCE gives a per-login proof with nothing static to steal.

    </details>

12. [Senior] Why are passkeys phishing-resistant and TOTP codes not?
    <details><summary>Answer</summary>

    A TOTP code can be typed into a fake site and relayed; a WebAuthn signature covers the
    challenge and the origin with a per-site key, so a look-alike domain gets nothing usable.

    **Follow-up:** A user loses the only device holding their passkey. — Synced passkeys or
    several registered authenticators reduce it; recovery becomes the weakest login path, so
    make it as strong as login (verified channel, delay, notification, identity proofing for
    high-value accounts).

    </details>

13. [Senior] What must a SAML assertion consumer service check, and what is signature wrapping?
    <details><summary>Answer</summary>

    Parse first with a hardened XML parser (no DTDs or external entities, so no XXE via the
    `SAMLResponse`; entity-expansion and size limits), and read identity only from the
    canonicalized, signature-verified element with comment-aware text extraction (in 2018, several
    libraries read `ceo@acme.com<!---->.evil.com` as `ceo@acme.com` while the signature, computed
    without comments, still verified). Then: exactly one assertion, and it is the element the
    signature references; issuer = the IdP of the tenant whose login this is; signature; *then*
    `InResponseTo` names a pending, random request ID issued to this browser session, consumed once
    (blocks unsolicited responses and login CSRF); audience and recipient are yours; not expired;
    assertion id not replayed. Signature wrapping keeps a genuinely signed element and adds a forged
    one where the business logic reads: `naive_acs` logs mallory in as the CEO, `acs` rejects it.

    **Follow-up:** You use a popular SAML library. Are you safe? — Safer, not safe: configure it
    strictly (signed assertions required, exact audience, no IdP-initiated logins unless needed,
    request IDs tied to the browser session) and keep it patched. In 2012 Somorovsky et al.
    found wrapping flaws in 11 of 14 frameworks.

    </details>

14. [Staff] A B2B SaaS must let each customer sign in with its own IdP. SAML or OIDC, JIT or
    SCIM, and how does a login find the right IdP?
    <details><summary>Answer</summary>

    Support SAML (most enterprise IdPs and buyers expect it) and OIDC, ideally behind one identity
    broker. Route by home-realm discovery from verified domains (DNS TXT proof); key accounts by
    (tenant, issuer, subject), never by email. Create accounts JIT if you must, but deprovision with
    SCIM: in `lifecycle_simulation`, JIT left 97 of 97 leavers with orphaned accounts that still
    worked an hour later (19 through API tokens), SCIM 0, with access ending within the 40-minute
    push delay. Offer enforce-SSO per tenant and keep a break-glass admin outside the customer's
    IdP.

    **Follow-up:** A customer's IdP administrator is malicious. — Inside their own tenant they
    are the authority by design (audit their actions). They must not reach anyone else: their
    IdP is trusted only for their tenant and verified domains, which is exactly where the
    email-linking `naive_acs` fails.

    </details>

15. [Staff] How do services authenticate each other in a zero-trust network?
    <details><summary>Answer</summary>

    Attested workload identities as short-lived certificates, mTLS and identity-based policy on
    every hop, end-user context in a signed token.

    **Follow-up:** Certificates live 1 hour and the CA is down for 2 hours. — Renewing at half-life
    you survive 30 minutes. From then on certificates expire at a steady rate: half of them by 45
    minutes, all of them by 60 (section 18). Use ~24-hour lifetimes renewed at half-life, a
    multi-region CA, and alarms on renewal failures long before expiry.

    </details>

16. [Staff] RBAC, ABAC, ReBAC: pick one for Google Drive-style sharing and justify.
    <details><summary>Answer</summary>

    ReBAC: access follows nested, inherited relationships. RBAC explodes into per-object roles;
    ABAC can't answer "who can see this file?" well.

    **Follow-up:** Enterprise customers also want 'only from managed devices during work hours'.
    — That is ABAC on top of ReBAC: relationships in the Zanzibar-style store, context (device
    posture, time) in a policy engine or as conditions attached to tuples.

    </details>

17. [Senior] Walk through `check(doc#viewer, carol)` when carol is in a nested group of the
    folder's viewers.
    <details><summary>Answer</summary>

    viewer = this ∪ editor ∪ parent→viewer: no direct tuple, editor/owner fail, parent →
    folder#viewer → `group:eng#member` → `group:sre#member` → carol. 6 dispatches.

    **Follow-up:** The same walk takes 40 ms in production. — Each dispatch is an RPC: run union
    branches in parallel, cache sub-checks per snapshot, flatten deep groups with a
    Leopard-style index, and look for one hot group on a hot shard.

    </details>

18. [Staff] Why are denials expensive in Zanzibar, and what helps?
    <details><summary>Answer</summary>

    A deny must exhaust every path (1,096 dispatches at depth 6, fan-out 3). Cache by snapshot
    for repeats; a Leopard index answers nested membership in one intersection; limit nesting.

    **Follow-up:** An attacker scripts deny checks against deep groups to exhaust the service. —
    Rate-limit checks per caller, cap depth and fan-out per check (fail closed past the budget),
    and serve group membership from an index so a deny costs one intersection.

    </details>

19. [Staff] What is the new-enemy problem and how do zookies solve it?
    <details><summary>Answer</summary>

    A stale snapshot applies an old ACL to new content. Content is stored with a zookie from a
    check after the ACL change; reads evaluate at a snapshot ≥ it (62.5% leaks → 0% at 200 ms
    replica lag).

    **Follow-up:** A third-party integration cannot carry zookies. — Fall back to a fresher (or
    fully consistent) check for content modified recently, or map the content version the
    integration does send to a snapshot server-side.

    </details>

20. [Staff] Why is caching a cycle-cut "false" a bug?
    <details><summary>Answer</summary>

    A cut result is false only on the current path; cached, it denies legitimate users in other
    contexts. Cache only untainted results.

    **Follow-up:** Cycles are rare. Why not forbid them? — Detecting a cycle on every write
    means a reachability query over the whole group graph, racy under concurrent writes; cutting
    paths and never caching tainted results is cheaper and still correct.

    </details>

21. [Senior] Explain envelope encryption and why key rotation doesn't re-encrypt data.
    <details><summary>Answer</summary>

    A per-object DEK encrypts the data and is stored wrapped by a KEK in the KMS. Rotating the KEK
    re-wraps keys (or nothing, when the KMS keeps old versions): 320 bytes for 5 tenant keys,
    ciphertexts untouched.

    **Follow-up:** Your KMS allows 5,500 requests/s and you need 50,000 decrypts/s. — Cache
    unwrapped keys with a bounded age, wrap object DEKs locally under cached tenant keys, and
    batch. The cache age is also how long a crypto-shred takes to bite (section 18).

    </details>

22. [Staff] Credential stuffing: why is per-account lockout useless, and what works?
    <details><summary>Answer</summary>

    One try per account never trips it (578 compromised either way), yet it lets attackers lock
    users out. What works: breach checks, a failure-ratio alarm driving challenges for unknown
    devices, MFA; per-IP limits only stop small botnets.

    **Follow-up:** Attackers now buy CAPTCHA solutions cheaply from solving farms. — Then the
    CAPTCHA is just a per-attempt cost. Lean on breached-password checks, device signals,
    risk-based MFA and new-device notifications, and track the attacker's cost per compromised
    account.

    </details>

23. [Senior] A user-supplied webhook URL feature. What could go wrong?
    <details><summary>Answer</summary>

    SSRF to `169.254.169.254` or internal ports. Egress proxy blocking private ranges after DNS
    resolution and on redirects; IMDSv2; least-privilege roles; timeouts and size limits.

    **Follow-up:** DNS rebinding: the host resolves to a public IP at validation, to
    169.254.169.254 at fetch time. — Resolve once inside the egress proxy and connect to that
    IP, re-check on every redirect, and block private ranges at the network layer as well.

    </details>

24. [Principal] Multi-tenant SaaS on a shared Postgres: how do you prevent cross-tenant leaks?
    <details><summary>Answer</summary>

    Tenant from the token; RLS with a non-owner app role; predicates as trees or bound
    parameters; tenant in every cache key, queue, prefix and log line; IDOR tests; per-tenant
    keys; silo the largest tenants.

    **Follow-up:** One tenant is 40% of the load and wants a dedicated database. — Silo it: same
    schema, its own cluster, routing by tenant in a catalog; keep RLS on everywhere so code
    paths stay identical; price the silo into the contract.

    </details>

25. [Principal] How do you honour a GDPR erasure request for data in backups and an immutable
    event log?
    <details><summary>Answer</summary>

    Crypto-shred: per-subject or per-tenant keys, delete the key, backups become noise. Mutable
    stores: delete and propagate deletion events; backups expire within documented retention.

    **Follow-up:** Analytics extracts went to a partner last month. — Erasure must reach
    processors too: contracts and an API for deletion requests, and a data map that includes
    exports. Prefer pseudonymous ids in analytics, with a mapping you can delete.

    </details>

26. [Principal] Design tamper-evident audit logging for a payment platform.
    <details><summary>Answer</summary>

    Structured events (actor, action, target, tenant, request ID, outcome) via an outbox into an
    append-only Merkle log in another team's account; signed, externally anchored tree heads;
    an independent monitor checking consistency proofs; no secrets; log access itself audited.

    **Follow-up:** Regulators require erasing a user's personal data, but the log is
    append-only. — Keep personal data out of entries (a pseudonymous id), or encrypt it per
    subject and shred the key; the Merkle tree covers the ciphertext, so history stays
    verifiable.

    </details>

27. [Principal] A signing key for your access tokens has leaked. Walk through the response and
    what you wish you had built earlier.
    <details><summary>Answer</summary>

    Mint a new key, make it the signer, remove the leaked `kid` from the keyring immediately
    (forcing re-auth for its tokens: refresh tokens are server-side, so sessions survive), revoke
    refresh families if the attacker may have them, search audit logs for tokens with the leaked
    `kid` issued outside your issuer's records, and rotate downstream secrets. Wish list: keys in
    an HSM/KMS so they can't leak, short TTLs, a rehearsed rotation runbook, per-service keys to
    bound blast radius, and issuance logs to tell forged from genuine tokens.

    **Follow-up:** 300 services cache your JWKS for an hour. How do you rotate without an
    outage? — Routine rotation: publish the new key at least one cache lifetime before signing
    with it (or rely on refetch-on-unknown-kid) and keep the old key until its last token
    expires; `key_rollover` rejects 0 tokens that way and hundreds otherwise. After a compromise
    you remove the leaked key at once and accept the forced re-authentication.

    </details>

28. [Principal] Your IdP, authorization service and KMS can each be down. What does each request
    do, and what does that cost in security?
    <details><summary>Answer</summary>

    Decide per action. Token verification keeps working on cached keys with stale-if-error (a 6-hour
    JWKS outage: 0 rejections vs 1,051 of 1,051 without a cache, while failing open accepted 15
    forgeries). Reads use cached authorization decisions with a staleness budget; permission
    changes, payouts and exports fail closed. Decryption uses DEKs cached for a bounded age (99.8%
    of reads served in a 4-hour KMS outage). The price is that revocations and crypto-shreds lag by
    TTL + stale, so the budget is a security decision, written down. Add staged key rotation (the
    Azure AD 2021 lesson), certificate lifetimes long enough to ride out a CA outage, break-glass
    access outside the IdP, and game days.

    **Follow-up:** Your CISO says 'fail closed everywhere'. — Then the security plane's
    availability is the product's: Google's 47-minute User ID outage in 2020 became an outage of
    almost every authenticated service. Show that bounded staleness still enforces revocation
    within a known time, fail closed where that time is unacceptable, and get the per-action
    budget signed off.

    </details>

## 23. Exercises

1. **Break the verifier.** In `verify` in `tokens.hpp`, delete the line that tests
   `header.get("alg") != key->alg`. Predict which checks fail and whether either forgery now passes,
   then run the check.
   <details><summary>Observed</summary>

   Nothing fails, and both forgeries are still rejected: the check's line now reads
   `pinned algorithm per kid rejects both forgeries  (bad signature)` instead of
   `(alg does not match the key)`. `Key::verify` chooses by the *key's* algorithm, so an `alg: none`
   token or an HMAC made with the public key fails at the RSA signature check. The explicit test is
   defence in depth; the forgeries only pass when the header chooses the algorithm, which is what
   `naive_verify` does.

   </details>

2. **Break the cache.** In `Zanzibar::_check`, cache results even when `tainted` is true. Which
   check catches it, and why does it need cyclic random worlds to fail?
   <details><summary>Observed</summary>

   "cached Check returns the same answers" fails, and only it: 8 wrong answers among 34,985 cache
   hits. The number depends on the order of the questions, because it decides which cut is reached
   first. Only a cycle produces a cut, and only a cut produces a tainted `false`; in a world without
   cycles the broken cache is never wrong.

   </details>

3. **Break the AEAD.** In `open_` in `envelope.hpp`, decrypt before verifying and skip the tag check
   when the ciphertext is shorter than 16 bytes. Which bit-flip counts change?
   <details><summary>Observed</summary>

   The bit-flip check drops from 840/840 to 568/840 (the only failing line): every one of the
   272 flips of the 2-byte message's ciphertext and tag is silently accepted, while the 39-byte
   message is still fully protected. A test suite with only long messages would never notice
   (this one did not, until the short message was added).

   </details>

4. **Pepper.** Add an optional pepper (HMAC of the password under a key held outside the user
   store) to `passwords.hpp`; check that a stolen `rows` table without the pepper cracks nothing.
   Success criteria: the first line of the check still passes (40/40 accepted, 120/120
   rejected); the wordlist attack of "salting turns one pass over the wordlist into one pass PER
   USER" recovers every weak password with the pepper and **0** without it; the encoded string
   carries a pepper id, so a row under pepper v1 still verifies after v2 is added and is
   rehashed under v2 on its next login.
5. **Denylist.** Add a `jti` denylist to `verify` in `tokens.hpp` that expires entries at token
   `exp`; check instant revocation and that its size stays ≤ revocations/s × TTL.
   Success criteria: a revoked token is rejected on the very next request (exposure 0 s, vs the
   ~450 s = TTL/2 of "revocation exposure ..." for a 900-s token); at 1 revocation/s and a 900-s
   TTL the peak size is ≤ 900 entries and returns to 0 once the last revoked token expires.
6. **Benign reuse.** Give `RefreshTokenService` a 10-second reuse grace that returns the same
   successor token; check that a lost response no longer revokes the family while a replay after
   60 s still does.
   Success criteria: over 1,000 simulated lost responses retried within 10 s, 0 families revoked
   and every retry gets the *same* successor; 1,000 of 1,000 replays at 60 s revoke the family;
   the existing "refresh rotation: reusing an old token revokes the whole family" line passes.
7. **Reverse index.** Implement `lookup_resources(user, relation, namespace)` ("which docs can carol
   view?") and check it against `brute_force`.
   Success criteria: identical sets for every (user, relation) in the 80 random worlds of section 3
   of the check (the same 21,024 questions "Check == brute-force least fixpoint" asks); and fewer
   `_check` calls than "Check every doc in the namespace" on a 1,000-doc namespace (report both
   counts).
8. **Signed tree heads.** Sign `MerkleLog` roots with `ToyRSA` and write a `Monitor` that keeps the
   last head and rejects any new head without a valid consistency proof; add a check with a forked
   log.
   Success criteria: 100 honest appends accepted, each consistency proof ≤ ⌈log₂ n⌉ + 1 hashes (the
   check's proofs reach at most 7 for n ≤ 64); a fork that rewrites one past entry is rejected at
   the first head the monitor sees after the split (detection delay: 1 head), and a head with a bad
   signature is rejected before any proof is fetched.
9. **Adaptive attacker.** Make the stuffing attacker throttle each IP below the per-IP limit and
   rotate user agents; measure how many IPs it needs for the same throughput, and which defence
   still detects it.
   Success criteria: reference from `./run security/abuse`: with 100 IPs the per-IP limit lets ~60
   attempts per IP through in 6 h (6,061 reached the hash), so 60,000 attempts need **≥ ~1,000
   IPs**; at 20,000 IPs the per-IP limit stops nothing (578 compromised, as with no defence), and
   only the breach check (96) and the site-wide failure-ratio challenge (32, with 18,100 attempts
   reaching the hash) still work. Your adaptive run should reproduce that ordering; rotating user
   agents must change none of these numbers (no defence looks at them).
10. **OIDC at the front door.** Add `oidc_login()` to `federation.hpp`: validate an ID token
    (signature with the tenant IdP's keys fetched through the `Cache` of `degraded.hpp`, `iss`,
    `aud` = your client id, `nonce` bound to the browser session, `exp`). Add checks that the OIDC
    versions of the attacks in section 8 of `security_check.cpp` fail: wrong `aud`, a replayed
    `nonce`, a token from another tenant's issuer, and a key the cache has not seen yet (refetch
    once, then reject).
    Success criteria: 20/20 legitimate logins succeed across two tenants; all four attacks rejected
    with distinct reasons; an unknown `kid` causes exactly **1** JWKS refetch, not one per request
    (count fetches over 100 such tokens); a negative control that skips the `nonce` check accepts
    the replay.
11. **Design.** A one-page design doc (template in [`../principal/`](../principal/)) for
    authorization in a document-collaboration product with 100 million users: data model,
    consistency (zookies), caching, nesting limits, latency SLO, migration from per-service ACLs.
    Success criteria:
    - Check QPS and tuple storage estimated step by step. Reference: 20 M daily users × 30
      document opens × ~5 checks per open (the doc, its folder, list filtering) = 3 × 10^9
      checks/day ≈ 35k/s average, **~100k/s at a 3x peak**; 100 M users × 200 documents ×
      ~5 tuples (owner, shares, parent) = **10^11 tuples ≈ 10 TB** at ~100 bytes with indexes,
      before replication. For the same assumptions you should land within ±50%.
    - Names the consistency trade-off (zookies vs always-fresh checks) with the latency it costs.
    - A nesting or fan-out limit with the dispatch count it bounds (section 8's table).
    - What a Check does when the authorization service is down, per action (section 18).
    - A migration and rollback plan for the first product moved off its own ACLs.
    - Scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).
12. **Design.** Key management for a multi-tenant SaaS storing 5 PB: key hierarchy, KMS quotas,
    rotation schedule, BYOK, crypto-shredding on tenant deletion, and the incident plan for a
    compromised tenant key.
    Success criteria:
    - KMS calls per second at peak computed from the key hierarchy and cache TTLs, against a
      stated quota. Reference: with section 12's root → tenant key → DEK hierarchy, only tenant
      keys go to the KMS; 1,000 tenants × 200 servers each caching an unwrapped tenant key for
      5 minutes is at most 1,000 × 200 / 300 s ≈ **670 calls/s**, vs ~10^5 reads/s if every
      object's DEK were unwrapped by the KMS.
    - \$/month for the KMS and the re-wrap jobs, with the arithmetic and price assumptions
      (e.g. ~\$1 per key-month and ~\$0.03 per 10,000 requests, AWS KMS list prices in 2024):
      670/s × 2.6 M s ≈ 1.7 × 10^9 requests ≈ **\$5k/month**, plus \$1 for the root key (or \$1k if
      each of the 1,000 tenants brings its own KMS key). A root rotation re-wraps 1,000 tenant
      keys, not 5 PB (section 12: 320 bytes for 5 keys).
    - Blast radius of one leaked tenant key (that tenant: ~5 TB on average) and of one leaked
      root key (all 1,000 tenants, 5 PB).
    - Time for a crypto-shred to take effect, including every cache's TTL + stale window (with
      section 18's 5-minute cache and 6 hours of stale-if-error: up to ~6 h 5 min).
    - Behaviour during a 4-hour KMS outage, and the rollback plan for a bad rotation.

## 24. Resources

- Pang et al., *Zanzibar: Google's Consistent, Global Authorization System*, USENIX ATC 2019.
- Ward and Beyer, *BeyondCorp: A New Approach to Enterprise Security*, ;login: (USENIX), 2014.
- OWASP, *Password Storage Cheat Sheet*, *Credential Stuffing Prevention Cheat Sheet*, *Server
  Side Request Forgery Prevention Cheat Sheet*, *API Security Top 10* (2023), https://owasp.org.
- NIST SP 800-63B, *Digital Identity Guidelines: Authentication and Lifecycle Management*;
  NIST SP 800-38D (GCM); RFC 9106 (Argon2), RFC 7914 (scrypt), RFC 8018 (PBKDF2).
- RFC 7519 (JWT), RFC 8725 (JWT BCP), RFC 7517 (JWK), RFC 6749 (OAuth 2.0), RFC 7636 (PKCE),
  RFC 9700 (OAuth 2.0 Security BCP), RFC 8705 (mTLS-bound tokens), RFC 9449 (DPoP), OpenID
  Connect Core 1.0, W3C Web Authentication.
- RFC 6962 and RFC 9162 (Certificate Transparency); https://certificate.transparency.dev.
- SPIFFE specifications, https://spiffe.io; SLSA, https://slsa.dev; Sigstore, https://sigstore.dev.
- Adam Shostack, *Threat Modeling: Designing for Security* (Wiley, 2014).
- Ross Anderson, *Security Engineering*, 3rd edition (Wiley, 2020).
- Google, *Building Secure and Reliable Systems* (O'Reilly, 2020).
- AWS, *AWS Key Management Service Developer Guide*: envelope encryption, key rotation,
  encryption context.
- Troy Hunt, Pwned Passwords k-anonymity range API documentation, https://haveibeenpwned.com/API/v3.
- OASIS, *Security Assertion Markup Language (SAML) V2.0* (2005); RFC 7643 and RFC 7644 (SCIM 2.0,
  2015).
- Somorovsky, Mayer, Schwenk, Kampmann, Jensen, *On Breaking SAML: Be Whoever You Want to Be*,
  USENIX Security 2012.
- Kelby Ludwig (Duo Labs), *Duo Finds SAML Vulnerabilities Affecting Multiple Implementations*
  (February 2018): the XML-comment NameID truncation.
- OWASP, *XML External Entity Prevention Cheat Sheet*.
- Microsoft, preliminary root-cause analysis of the Azure Active Directory authentication errors,
  15–16 March 2021 (Azure status history).
- Google Cloud, incident report for the Google authentication outage of 14 December 2020 (Google
  Cloud Service Health).
