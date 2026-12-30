# MSix transport security

Assignments 002 and 003, updated for the 0.3.1 patch (API 0.3). How MSix authenticates servers and admits clients, how to operate certificates (generation, configuration, renewal, rotation), and which resource-exhaustion protections exist. It applies to the recommended MsQuic backend; the section on other backends explains what changes with GNS and ENet. The Assignment 003 review of key rotation, revocation and renewal is in [Key, revocation and renewal requirements](#key-revocation-and-renewal-requirements-assignment-003-review).

## Threat model in one page

| Threat | Protection |
|---|---|
| Eavesdropping / tampering on the wire | TLS 1.3 (MsQuic, Schannel). MSix implements no cryptography of its own. |
| Impersonating a server (man-in-the-middle, fake server address in a list) | The client pins the server certificate's SHA-256 fingerprint, taken from a **signed** server list; or, without pins, validates the chain against the Windows trust store (CA mode). |
| Forged or modified server list | ECDSA P-256 / SHA-256 signature by the discovery service; clients trust only its public key. Lists expire. |
| Expired, not-yet-valid or wrong certificate | Rejected by the client (pinned mode: MSix check; CA mode: Schannel). Servers refuse to start with such a certificate. |
| Unauthorised players | `IConnectionValidator` checks an application auth token (for example a session ticket from your account service) before the connection becomes visible. **Without a validator every well-formed client is admitted**: installing one is the application's job. |
| Half-open connection floods | `max_pending_connections` with displacement of stalled handshakes, at most min(8, `max_connections_per_address`) handshakes per address (0.3.1), `Timeouts::handshake`; QUIC address validation (Retry) under load. |
| One host opening many connections | `max_connections_per_address` (concurrent) and `connection_attempts_per_address` (rate, 0.3). |
| Connection-attempt floods, single or distributed | Attempt token buckets per address and in total (0.3), checked before TLS work (MsQuic) or before the server accepts (GNS). |
| Replay of an older server list (with a withdrawn certificate) | `VerifyOptions::min_issued` rollback protection (0.3). |
| Oversized or malformed input | Size limits on messages, auth tokens and queues; any malformed frame closes the offending connection only. |

Out of scope for now: client certificates (mutual TLS), revocation checking (CRL/OCSP) of CA-issued certificates in CA mode, DDoS absorption (the job of hosting providers and network filtering), revocation lists for pinned self-signed certificates (rotation through the signed list replaces revocation).

## Server authentication

A client verifies the server in one of three modes. The mode follows from `ConnectOptions` and `SecurityConfig`:

| Mode | When | What is checked | Use |
|---|---|---|---|
| **Pinned** | `ConnectOptions::identity.pinned_sha256` is non-empty | The certificate's SHA-256 fingerprint must equal one pinned value **and** the current time must be inside its validity period. No CA chain is needed. | **Community servers** (self-signed certificates), fingerprints from the signed server list. |
| **CA** | No pins, `allow_unauthenticated_servers == false` (default) | Schannel validates the chain to a root in the Windows trust store, the server name (`identity.server_name` or the endpoint host) and the validity period. | Operators with publicly trusted certificates (for example Let's Encrypt) and DNS names. |
| **Unauthenticated** | No pins and `allow_unauthenticated_servers == true` | Nothing. Every connect logs a warning. | Development only. |

A rejected certificate ends the connection attempt with `DisconnectReason::AuthenticationFailed`; `DisconnectInfo::detail` says why (for example "server certificate … does not match any pinned fingerprint", "server certificate has expired", or the TLS alert for CA failures). The server never sees such a connection.

Implementation note: pinned mode asks MsQuic for the peer certificate as portable DER bytes (`QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES`) and checks it during the handshake, rejecting with the TLS `bad_certificate` alert. Being byte-based, the check carries over unchanged to a Linux (quictls) build.

### Defaults are secure

| Setting | Default | Effect |
|---|---|---|
| `SecurityConfig::allow_unauthenticated_servers` | `false` | `connect()` without pins uses CA mode (MsQuic) or fails with `AuthenticationUnavailable` (GNS, ENet, memory). |
| `SecurityConfig::certificate_thumbprint` | empty | `listen()` with MsQuic fails with `CertificateError`… |
| `SecurityConfig::allow_ephemeral_certificate` | `false` | …unless this development switch is set. |

## Trusted server discovery

The discovery service (master server / server browser backend) publishes the servers it vouches for in a **signed server list** (`msix/transport/discovery.hpp`):

```
MSIX-SERVER-LIST 1
issued 1796678037
expires 1796764437
server EU%20Central%20%231 203.0.113.10 27015 0a978ccf…e66d
server US%20East 198.51.100.7 27015 5be1…91c2,77d0…aa13
signature 165cf0c2…394c
```

* Signed with ECDSA P-256 over SHA-256 (Windows CNG); the signature covers every byte before the `signature` line. Lists larger than `discovery::kMaxSignedListBytes` (64 MiB) are refused before any work (0.3.1; 0.3.0 hashed only the first 4 GiB of larger input, which allowed unsigned content to be appended: audit A-H1).
* Clients ship with the discovery **public** keys only and call `discovery::verify(list, VerifyOptions)` (several trusted keys plus rollback protection through `min_issued`; the single-key overload `verify(list, public_key, now)` has no rollback protection). Verification checks the signature *before* interpreting anything, then the structure, then `issued <= now + 5 min` and `now < expires`.
* Each record yields ready-to-use pinned connect options: `record.connect_options()`.
* How the list travels (HTTPS, CDN, file) does not matter for integrity. Line endings are normalised to LF before verification, so lists that passed through CRLF-converting tools still verify. Any change to the signed content fails. The signature line itself tolerates harmless re-encodings (hex case, `:` or space separators, a missing final newline), and ECDSA signatures are inherently malleable: a different valid encoding of the same signature verifies too. Neither lets content change.
* Expiry bounds how long a stolen-then-revoked server entry stays usable: keep lists short-lived (hours) and re-sign continuously. `msix_certtool sign` defaults to 6 hours and needs `--force` for more than 24.
* A list is not bound to an application, environment or region: **use one signing key per audience** (for example separate keys for staging and production), or an attacker on the fetch path can substitute another valid list signed by the same key (audit A-M8; a signed audience field is planned for 0.4).

Key handling: the private key (`msix-ecdsa-p256-priv:…`) must exist only on the discovery service, ideally in a secrets manager. Since 0.3, `discovery::verify(list, VerifyOptions)` accepts several trusted public keys (rotation) and a `min_issued` floor (rollback protection); see the requirements review below.

## Connection admission (player authentication)

`Transport::set_connection_validator(IConnectionValidator*)` installs a server-side hook that runs after the MSix handshake checks (application id, versions, channel layout, limits) and before `on_connected()`:

* `ConnectionRequest` carries the pending `ConnectionId`, remote endpoint, negotiated protocol version and the client's `ConnectOptions::auth_token` (opaque bytes, at most `max_auth_token_size`). With MsQuic the token travels inside TLS 1.3 and, with pins or CA mode, only to an authenticated server. With GameNetworkingSockets, with ENet (plaintext) or with `allow_unauthenticated_servers`, it goes to an **unverified** peer: never send real credentials that way. Every listed community server receives the tokens of players who join it, so make tokens single-use, short-lived and bound to the target server (for example to its certificate fingerprint), so a malicious server cannot replay them elsewhere.
* Return `accept()`, `reject(code)` (the client receives `RejectedByServer` with `application_code = code`), or `defer()` and call `Transport::complete_validation(id, accept, code)` later, for example after an HTTPS call to your account service. A deferred connection counts against `max_pending_connections` and is dropped with `HandshakeTimeout` if `Timeouts::handshake` expires first.

MSix does not define the token format. Recommended: a short-lived ticket issued by your account service, bound to the server's address, validated server-side; never a long-lived password.

## Resource-exhaustion protections (review)

| Resource | Limit | Default | Behaviour when exceeded |
|---|---|---|---|
| Admitted connections | `max_connections` | 1024 | `REJECT ServerFull` |
| Connections still in the handshake or awaiting validation | `max_pending_connections` | 128 | The connection that has waited longest for its HELLO is closed to make room (0.3.1); if all pending connections await the validator, the new connection is closed immediately |
| Handshakes per address (0.3.1) | min(8, `max_connections_per_address`); cannot exceed 8; 0 disables it with all per-address limits | 8 | `REJECT AddressLimit` (temporary; clients should retry after backoff). Counts connections awaiting the validator. IPv6 counted per /64, link-local per address |
| Deferred validations (0.3.1) | half of `max_pending_connections` in total; half the per-address handshake cap per address | 64 / 4 | `REJECT ServerFull`. Validators should reject malformed tokens synchronously and defer only plausible ones, so a slow account service cannot be exploited; a later `complete_validation()` for a refused connection returns `InvalidState` |
| Time to finish the handshake | `Timeouts::handshake` | 5 s | Closed (`HandshakeTimeout`); frees the pending slot |
| Admitted connections per IP | `max_connections_per_address` | 16 (0 = off) | `REJECT AddressLimit`; NAT'd players share an address, so keep it generous. IPv6 counted per /64 (0.3.1). |
| Auth token size | `max_auth_token_size` | 4096 | Client: `InvalidArgument`; server: `REJECT ProtocolError` |
| Reliable / unreliable message size | `max_reliable_message_size` / `max_unreliable_message_size` | 256 KiB / 1100 B | Sender: `MessageTooLarge`; receiver: `MalformedMessage` disconnect |
| Outbound queue per connection | `max_queued_bytes_per_connection` | 4 MiB | `QueueFull` backpressure to the application |
| Malformed frames | — | — | The offending connection is closed; others are unaffected |
| Spoofed-source handshake floods | MsQuic | — | QUIC address validation (stateless Retry) and the 3× anti-amplification limit are built into the protocol |
| New connection attempts per source IP (0.3) | `connection_attempts_per_address` | burst 20, then 5/s | Refused before any handshake work: MsQuic returns `CONNECTION_REFUSED` from the listener (no TLS), GNS closes before `AcceptConnection` (no ConnectOK), ENet/memory close on arrival. Counted in `TransportStats::total_rate_limited`. IPv6 sources count per /64, with an extra bucket per /48 at 16 times the per-address limits (0.3.1). Limitation: MsQuic reports attempts before validating the source address, so an attacker who can spoof a player's address can use up that address's budget (audit A-M5, planned for 0.4). |
| New connection attempts in total (0.3) | `connection_attempts_total` | burst 1000, then 500/s | Same; bounds the handshake work of a distributed flood. The burst lets a full server's players reconnect after a restart. |
| Rate-limiter memory | internal | 65,536 tracked addresses | Idle entries are pruned; when the table is full, unknown addresses are judged by the total bucket only, so spoofed-source floods cannot grow memory. |

How the attempt limits interact with the reference client's reconnect policy (exponential backoff from 250 ms with jitter): after a server restart, 1000 players reconnect within the total burst, and a NAT'd group of up to 20 players fits one address burst. Raise both for larger servers or big NAT pools (for example campus or carrier-grade NAT), and lower them for small community servers.

Remaining gap: no global bandwidth cap across all connections. Front-line volumetric DDoS protection belongs to the hosting network.

## Certificate operations (Windows)

All commands use `msix_certtool.exe` (installed next to the DLL; it uses only the public API). Certificates live in the Windows certificate store; `--store machine` (LocalMachine\My) needs an elevated prompt and suits servers running as a service, `--store user` (default, CurrentUser\My) suits servers running under a user account. The server process must be able to read the private key.

### 1. Generate

```bat
msix_certtool create --subject "CN=eu-central-1.example.net" --days 90
```

prints the SHA-1 **thumbprint** (store identifier) and the SHA-256 **fingerprint** (what clients pin). The key is RSA-2048 in the Microsoft Software Key Storage Provider; the certificate has the server-authentication EKU.

A CA-issued certificate instead: import its PFX with `Import-PfxCertificate -CertStoreLocation Cert:\CurrentUser\My -FilePath server.pfx -Password (Read-Host -AsSecureString)` and use its thumbprint.

### 2. Configure the server

```cpp
cfg.security.certificate_thumbprint = "BC565F3ED852E4C13848FD70D7889C047D145CAD";
cfg.security.certificate_store = CertificateStore::CurrentUser;
```

`listen()` fails with `CertificateError` (and logs why) if the certificate is missing, has no accessible private key, is expired or is not yet valid, and logs a warning when it expires within `expiry_warning` (14 days). `Transport::certificate_fingerprint()` returns the fingerprint to publish.

### 3. Publish

```bat
msix_certtool keygen --private discovery.key --public discovery.pub      (once, on the discovery service)
msix_certtool sign --key discovery.key --servers servers.tsv --out servers.signed --valid-hours 6
msix_certtool verify --key discovery.pub --list servers.signed
```

`servers.tsv`: `name<TAB>host<TAB>port<TAB>sha256[,sha256…]` per line.

### 4. Renew and rotate (no downtime)

1. **Create** the next certificate on the server host (`msix_certtool create …`) while the current one is still valid (start at least one list lifetime + one client cache lifetime before expiry; the 14-day warning is the backstop).
2. **Publish both** fingerprints for that server: `current,next` in `servers.tsv`, re-sign. Clients accept either.
3. **Wait** until every client holds the new list (≥ the old list's `expires`).
4. **Switch** the server to the new thumbprint and restart it (or start a new instance).
5. **Retire**: publish only the new fingerprint, then `msix_certtool remove --thumbprint <old>`.

Compromised key: publish a list without the compromised fingerprint immediately (clients reject the old certificate once their cached list is replaced; short list lifetimes bound the exposure), then rotate as above.

### Development

`allow_ephemeral_certificate = true` makes `listen()` generate a two-day self-signed certificate whose key is deleted on a clean shutdown (after a crash the key stays in the user's key store; development only) (the examples' `--dev-certificate 1`, tests and benchmarks). Clients still pin its fingerprint, so development exercises the production verification path.

## Key, revocation and renewal requirements (Assignment 003 review)

The trust chain has three secrets with different lifetimes. For each: what MSix enforces, what the operator or application must do, and the residual risk.

### 1. Discovery signing key (trust anchor shipped in clients)

| | |
|---|---|
| **MSix provides** | `VerifyOptions::trusted_public_keys`: a list verifies if *any* trusted key signed it (0.3). |
| **Requirement R1** | Every client build ships **two** public keys: the active key and a standby key whose private half is generated now and kept offline (hardware token or offline vault). |
| **Requirement R2** | Planned rotation: (1) ship clients trusting {active, standby}; (2) once enough clients have updated, the discovery service signs with the standby key; (3) the next client release trusts {new active, new standby}. The overlap must be at least the longest time a client can go without updating. |
| **Requirement R3** | Compromise of the active key: switch signing to the standby key immediately and ship a client update that removes the compromised key. Until clients update, an attacker holding the compromised key can sign lists that clients accept. That window is bounded by client update adoption, not by MSix. |
| **Residual risk** | A client that trusts only compromised keys cannot recover without an update. R1 exists to avoid that. |

### 2. Server certificates and their revocation

Pinned community-server certificates are self-signed, so there is no CA revocation list. **Revocation is removal from the signed list**:

| | |
|---|---|
| **MSix provides** | Lists expire (`expires`). Rollback protection (`VerifyOptions::min_issued`, 0.3) refuses any list older than the newest one a client has accepted, so a withdrawn fingerprint cannot be resurrected by replaying an older, still-unexpired list. The pinned check refuses expired certificates. |
| **Requirement R4** | List lifetime: at most **6 hours**, re-signed at least hourly. `msix_certtool sign` enforces this by default: 6 h unless `--valid-hours` is given, more than 24 h only with `--force`, at most 8784 h. A list signed with `--force` widens the window accordingly. The revocation window, during which a client may still trust a withdrawn certificate, is at most the lifetime of the list it already holds. |
| **Requirement R5** | Clients persist the newest accepted `issued` value across restarts and pass it as `min_issued`. Without persistence, a restarted client accepts any unexpired list (the window grows to the list lifetime again). |
| **Requirement R6** | Clients refresh the list on start and before every reconnect, including after `AuthenticationFailed`. The reference client does this. |
| **Requirement R7** | Compromised server key: publish a list without that fingerprint immediately, rotate the server (below), and delete the old key (`msix_certtool remove`). |
| **Residual risk** | Up to the list lifetime (6 h when R4 is followed), a client that has not refreshed may still connect to an attacker holding the withdrawn certificate *and* able to intercept traffic to that server's address. Shorter lifetimes shrink the window at the cost of more signing and fetching. |

### 3. Server certificate renewal

| | |
|---|---|
| **MSix provides** | `listen()` refuses expired or not-yet-valid certificates and warns within `expiry_warning` (14 days). **0.3:** a running server re-checks every 10 minutes and logs a warning inside the warning window and an error once the certificate has expired, because from that moment clients reject the server. |
| **Requirement R8** | Validity: issue certificates for at most **90 days**, renew at **30 days** remaining. Pass `--days 90` explicitly: `msix_certtool create` and `SelfSignedOptions` still default to 365 days. Automate with `msix_certtool create` plus publishing, using the 5-step rotation above. |
| **Requirement R9** | Renewal currently needs a server restart (or a second instance) to load the new thumbprint. Schedule it inside the overlap window, when both fingerprints are published. Clients reconnect automatically (reference client: backoff, then rediscovery on `AuthenticationFailed`). |
| **Requirement R10** | Monitor the log for the expiry warning and error lines, or check `msix_certtool show --thumbprint …` from operations tooling. |
| **Not yet supported** | Hot reload of the server certificate without a restart (MsQuic allows a new configuration per new connection). This is a candidate for a later assignment; not added now, to prioritise stability. |

## Other backends

| | MsQuic (default) | GameNetworkingSockets | ENet |
|---|---|---|---|
| Encryption | TLS 1.3 | AES-256-GCM | none |
| Server authentication | pinned or CA | **none** (open-source build) | none |
| `connect()` with secure defaults | works (pinned / CA) | `AuthenticationUnavailable` | `AuthenticationUnavailable` |
| Required opt-out | — | `allow_unauthenticated_servers = true` | same |

The application protocol is identical on every backend; only this security policy differs, and it is enforced by MSix rather than left to each library.
