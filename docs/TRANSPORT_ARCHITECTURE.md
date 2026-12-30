# MSix transport architecture

Assignment 001, Phases 2 and 4. This document covers the reusable transport module (`msix_transport`), the reasoning behind its design, and its known limitations.

## Decision

**MSix uses MsQuic (v2.6.4) as its primary transport.** GameNetworkingSockets stays a supported alternative backend; ENet remains for comparison only. The default in `TransportConfig::backend` is `BackendKind::MsQuic`.

The evidence (details in BENCHMARK_RESULTS.md):

| Requirement | MsQuic | GNS | ENet |
|---|---|---|---|
| Security (internet-facing community servers) | TLS 1.3, server authentication possible | encrypted, **unauthenticated** | **none** |
| Reliable tail latency under loss (64 players) | most consistent: p99 250 ms @50 ms/10%, 409 ms @100 ms/10% | worst in almost every lossy cell (369 / 540 ms) | best ≤5% loss, **collapses at 10%** (291 ms / 3.3 s) |
| Congestion control | Cubic, pacing | none (fixed rate) | crude throttle |
| Bursts (unreliable delivery) | 98% | 97.6% | 67–95% (throttle drops) |
| Dead-peer detection, 5 s timeout | 5.0 s | 7.2 s | 8.9 s |
| CPU, 512 players (light workload) | 45% of a core, multi-threaded | 40–62% of **its single service thread** | 26.5%, single-threaded |
| Memory, 512 players | 41 MB | 22 MB | 10.5 MB |
| Wire overhead per player | ~6.0–6.3 kB/s | ~5.8 kB/s | ~4.5 kB/s |
| Reliable delivery, all scenarios incl. 3 s outage | 100% | 100% | 100%, except 99.5% at 200 ms RTT and 10% loss (audit A-M11) |

Why MsQuic over the alternatives:

1. **Security is a hard requirement for community-hosted servers exposed to the internet.** ENet offers nothing; adding a secure channel to it would mean designing a cryptographic protocol, which this project rules out. GNS encrypts but cannot authenticate in its open-source build. MsQuic is the only candidate that can authenticate servers with a standard protocol.
2. **Behaviour on bad networks matters more than the best case.** MsQuic was never the worst in any lossy cell and was the best at 10% loss. ENet's 3-second tail at 10% loss and GNS's consistently higher tail come from their designs (doubling timers, a 60 ms retry floor), not from tuning.
3. **Scalability.** GNS and ENet do all protocol work on one thread. GNS's service thread already used 40–62% of a core for 512 players at only 3.8 kB/s each of payload. Real servers send far more (entity replication grows with player density), so a one-core ceiling is a structural limit. MsQuic spreads connections across worker threads.
4. **Adaptive congestion control** protects players and hosts on congested links. GNS cannot back off below its fixed pacing rate.

What MsQuic costs, and how each cost is handled:

| Cost | Mitigation |
|---|---|
| Each server needs a certificate | Next step (follow-up assignment): a community server generates a self-signed certificate on first start and persists it; the server list publishes its fingerprint; clients pin it, as SSH does with host keys. Today `SecurityConfig` accepts a store thumbprint, or generates an ephemeral certificate for development, and clients skip validation by default (development only). |
| Schannel TLS 1.3 requires Windows 11 / Server 2022+ | For Windows 10 hosts and the future Linux port, build MsQuic with `QUIC_TLS_LIB=quictls` (OpenSSL fork, Apache-2.0). The overlay port is the place to add that option. |
| About 52 kB memory per connection | 1000 players ≈ 52 MB: acceptable for a dedicated server. |
| ~10% more bytes on the wire than GNS | Acceptable. Snapshot compression in the replication layer will dominate the bandwidth budget. |
| `msquic.dll` must ship with the server | Copied by the build (`MSIX_TRANSPORT_RUNTIME_DLLS`). MIT licence. |

When GNS is the better choice: closed or LAN deployments on Windows 10 where certificate handling is unwanted. The backend switch is one configuration value, and both backends pass the same 10 integration tests.

## Layering

```
 ┌──────────────────────────────────────────────────────────────┐
 │ Application (game-mode server, client adapter, tools)        │  owns message formats & gameplay
 └───────────────▲───────────────────────────────┬──────────────┘
                 │ ITransportHandler callbacks   │ Transport API
 ┌───────────────┴───────────────────────────────▼──────────────┐
 │ MSix session layer  (src/transport/src/transport.cpp)        │
 │  • handshake + version negotiation   • connection ids        │
 │  • framing + validation (wire.cpp)   • unreliable sequencing │
 │  • priority scheduler + bandwidth    • heartbeats, deadlines │
 │  • statistics                                                │
 └───────────────▲───────────────────────────────┬──────────────┘
                 │ IBackendSink                  │ IBackend
 ┌───────────────┴───────────────────────────────▼──────────────┐
 │ Backend adapter: GNS | ENet | MsQuic | Memory (tests)        │
 └───────────────────────────────┬──────────────────────────────┘
                                 ▼
                     UDP sockets (Winsock today)
```

Every MSix-level rule (handshake, version check, sequencing, priorities, bandwidth, malformed-message policy, statistics) lives once in the session layer. A backend only moves opaque frames over connections, so:

- application code never sees a backend type (engine and library independence);
- behaviour is identical across backends, which is what made a fair comparison possible;
- replacing the backend later (for example GNS → MsQuic when certificates become mandatory) touches one adapter file.

## Public interface

Headers live in `src/transport/include/msix/transport/`:

| Header | Contents |
|---|---|
| `transport.hpp` | `Transport` (create / listen / connect / send / disconnect / poll / flush / stats), `ITransportHandler`, `ConnectionInfo`, `DisconnectInfo` |
| `config.hpp` | `TransportConfig`, `ChannelConfig`, `VersionRange`, `BandwidthLimit`, `Timeouts`, `SecurityConfig`, `validate()` |
| `types.hpp` | `ConnectionId`, `ChannelId`, `Delivery`, `Priority`, `Endpoint`, `DisconnectReason`, `ErrorCode`, `Result<T>` |
| `stats.hpp` | `SessionCounters`, `LinkMetrics`, `ConnectionStats`, `TransportStats` |
| `backend.hpp` | `IBackend` / `IBackendSink` contract for adapter authors, `create_backend()` |
| `memory_backend.hpp` | In-process backend with fault injection, for tests |
| `certificates.hpp` | Server certificate management: create, find, list, remove, inspect, validity (0.2) |
| `discovery.hpp` | Signed server lists: signing keys, sign, verify (0.2) |
| `export.hpp` | DLL export macro and API version, `library_version()` (0.2) |
| `msix_transport.hpp` | Umbrella header (0.2) |

### How each requirement maps to the API

| Requirement | Implementation |
|---|---|
| Server listening | `Transport::listen(Endpoint)`; port 0 selects a free port (`bound_port()`). |
| Client connections | `Transport::connect(Endpoint)` returns a `ConnectionId` immediately; `on_connected` / `on_disconnected` follow. |
| Connection identifiers | `ConnectionId`: 64-bit, never reused within a `Transport`, so a stale id cannot address a newer connection. Backend handles are never exposed. |
| Lifecycle events | `on_connected` only after the MSix handshake; exactly one `on_disconnected` per visible connection, with a `DisconnectReason`, the application close code and diagnostics. Server-side connections that never finish the handshake are invisible to the application. |
| Reliable delivery | Channels declared `Delivery::Reliable`: guaranteed, ordered within the channel. |
| Unreliable sequenced delivery | Channels declared `Delivery::UnreliableSequenced`: best effort. A 16-bit per-channel sequence number (wrap-aware, RFC 1982 style) discards anything older than the newest delivered message, so stale or duplicated state never reaches the application. |
| Message prioritisation | `Priority` per channel. When MSix queues data (bandwidth limit or backend backpressure), the scheduler drains `Critical > High > Normal > Low`. GNS maps priorities to lanes (native priority scheduling); MsQuic maps them to stream priorities; ENet has no native priorities, so only the MSix scheduler orders ENet traffic. |
| Connection timeouts | `Timeouts::connect` bounds transport connect + handshake; `Timeouts::handshake` frees server slots held by silent peers; `Timeouts::idle` is passed to the backend's liveness detection; MSix heartbeats (`Timeouts::heartbeat`, default idle/3) keep silent connections observable. |
| Network statistics | `connection_stats(id)`: session counters, scheduler queue (current and peak), backend RTT, loss estimate, pending bytes, send rate and wire bytes where available. `stats()`: totals, accepted, rejected, timeouts, malformed disconnects. |
| Graceful disconnection | `disconnect(id, code)`: queued reliable data is flushed, a GOODBYE frame carries the code, and the backend lingers (bounded by `Timeouts::linger`). The peer sees `RemoteClose` with the code; the local side sees `LocalClose`. Destroying a `Transport` says goodbye to every open connection. |
| Configurable bandwidth limits | `BandwidthLimit` token bucket (rate + burst) per connection on application payload, plus `max_queued_bytes_per_connection` backpressure (`ErrorCode::QueueFull`) and `unreliable_max_queue_delay` (stale unreliable data is dropped instead of sent late). |
| Protocol version negotiation | Each peer declares `VersionRange{min,max}`; the server picks the highest common version and reports it in `ConnectionInfo::protocol_version`. On no overlap, the client gets `VersionMismatch` with the server's range. MSix's own framing version (`kWireFormatVersion`) and an `application_id` are checked in the same handshake. |
| Message formats independent of transport | Payloads are opaque bytes. The only framing MSix adds is a 1-byte channel tag (+2 bytes sequence on unreliable channels). |
| No custom cryptography | Encryption comes from the backend's standard mechanisms (AES-GCM in GNS, TLS 1.3 in MsQuic). MSix adds none. |

### Threading model

A `Transport` is single-threaded by contract: create, poll, send and destroy it from one thread, typically the server tick thread. All callbacks run inside `poll()` on that thread, and calling `send()` / `disconnect()` from a callback is safe. Backends may use internal threads (the GNS service thread, MsQuic workers) but must hand every event to the owning thread through `poll()`. Independent `Transport` instances may run on different threads; the client simulator runs one per worker thread.

Recommended tick:

```cpp
transport->poll(handler, budget);   // receive + dispatch (waits up to `budget` for traffic)
simulate();                         // gameplay; may call transport->send(...)
transport->flush();                 // end of tick: push batched data to the wire
```

## Wire format (wire format 2, API 0.2 and later)

Inside every backend message:

| Tag byte | Meaning | Body |
|---|---|---|
| `0x00`–`0x1F` | Data for application channel *n* | Reliable channel: payload. Unreliable channel: `u16` sequence (LE) + payload. |
| `0x80` | Control | `u8` type + body |

Control frames (reliable path only):

| Type | Body | Direction |
|---|---|---|
| 1 HELLO | `u32 'MSIX'`, `u8` wire version, `u32` application id, `u32` version min, `u32` version max, `u8` channel count, one descriptor byte per channel (delivery + priority), `u16` auth-token length, auth token. Bytes after the token are ignored by 0.3.1 and later, but rejected by 0.3.0, so optional extensions can be used only once 0.3.0 peers are retired | client → server |
| 2 WELCOME | `u32` negotiated version | server → client |
| 3 REJECT | `u8 DisconnectReason`, `u32` server version min, `u32` max, `u32` application code (validator reject code) | server → client |
| 4 GOODBYE | `u32` application close code | either |
| 5 HEARTBEAT | empty | either |

The channel-layout descriptors in HELLO make a mismatched channel table a clean handshake rejection instead of silent misdelivery.

All integers are little-endian. **Frozen across wire formats:** the control tag `0x80`, the HELLO prefix (type 1, `'MSIX'`, wire version) and the REJECT layout. A server reads only that prefix of a HELLO from another wire format and answers `REJECT(VersionMismatch)` (0.3.1; earlier versions closed the connection as malformed). Future wire formats must keep these parts unchanged, so that a version mismatch can always be refused cleanly. REJECTs with reason codes an older peer does not know are still decoded as malformed by that peer (audit A-L27), so new reason codes need care.

## Validation and malformed-message policy

`wire::decode` validates every frame before the session acts on it:

- empty frame or unknown tag;
- undeclared channel;
- frame on the wrong delivery path for its channel;
- truncated sequence or control body;
- control frame on the unreliable path;
- unknown control type, bad HELLO magic, trailing bytes, out-of-range reject reason;
- payload above the configured maximum.

Policy: **any validation failure closes that connection** with `DisconnectReason::MalformedMessage` and increments `total_malformed_disconnects`. Data before the handshake, a duplicate HELLO or an unexpected WELCOME is a `ProtocolError`. Other connections are unaffected. These cases are covered by unit tests, and against real sockets for all three backends (raw peers sending invalid frames, plus 3000 random UDP datagrams at the listen port).

## Backend adapters

| | GNS adapter | ENet adapter | MsQuic adapter |
|---|---|---|---|
| Reliable channel *n* | lane = channel priority | ENet channel *n* | *k*-th unidirectional stream of each side, `u32` length-prefixed frames |
| Unreliable channel *n* | unreliable message on that lane | ENet channel *n*, sequenced unreliable (`UNRELIABLE_FRAGMENT` above one MTU) | QUIC DATAGRAM |
| Events | global status callback → per-instance queue (routed via listen socket / `ConnectionUserData`); messages from a per-instance poll group; order: connects, then messages, then closes | `enet_host_service` on the owning thread; one host per outgoing connection (own socket) | MsQuic workers append to a queue; only the owning thread calls MsQuic APIs on connection/send-stream handles (prevents use-after-close and lock inversions with blocking `GetParam`) |
| Waiting in `poll()` | no wait primitive in GNS: 250 µs high-resolution sleeps | `WSAPoll` on all host sockets | condition variable |
| Close code transport | `k_ESteamNetConnectionEnd_App_Min + code` | disconnect data = code + 1 (0 = timeout) | QUIC application error code |
| Port 0 | not supported by GNS; adapter picks a free port first | native | native |
| Certificates | none | none | Schannel: thumbprint from `CurrentUser\My`, or an ephemeral self-signed RSA-2048 certificate (dev/bench only; key deleted on shutdown) |

## Design decisions and rationale

1. **A session layer above the libraries rather than exposing a library.** Version negotiation, sequencing semantics and the malformed-message policy must not depend on which library is underneath. It also gave the benchmark identical semantics across candidates.
2. **Poll-based, single-owner API.** Game servers are tick-driven. Delivering events on the tick thread removes locking from gameplay code and makes behaviour deterministic.
3. **Opaque payloads, declared channels.** Message formats stay entirely in the application, as the assignment requires. Channel layout is part of the handshake.
4. **ConnectionIds are never reused.** This avoids a class of bugs where a delayed reference hits a new player.
5. **MSix sequencing for unreliable traffic.** GNS and QUIC datagrams can deliver duplicates or reorder; latest-state semantics are what state replication needs.
6. **Heartbeats in the session layer.** Measured: GNS needed 12 s to detect a dead silent peer with a 1.5 s timeout, because its keep-alive interval is a fixed 10 s. MSix heartbeats bring this to about timeout + heartbeat interval on every backend.
7. **Bandwidth limiting on payload, in MSix.** Backends disagree on what "bandwidth" means (GNS fixed pacing, ENet throttle, QUIC congestion window). A payload-level token bucket gives operators one predictable knob, and the queue-full error gives the application backpressure.
8. **Pinned dependencies via the vcpkg manifest + overlay ports.** `vcpkg.json` pins the registry baseline and exact versions; overlays document every deviation from the registry.

## Changes in 0.2 (Assignment 002)

* **Server authentication is enforced by default.** MsQuic clients verify the server in pinned mode (SHA-256 fingerprint plus validity period, checked by MSix during the TLS handshake) or CA mode (Schannel chain, name and validity). Unauthenticated connections need an explicit opt-in, and backends that cannot authenticate (GNS, ENet) refuse to connect without it. Servers refuse to listen without a valid certificate. See docs/SECURITY.md.
* **Trusted discovery** (`discovery.hpp`): ECDSA P-256 signed server lists carry the fingerprints that clients pin.
* **Admission control:** `IConnectionValidator` with accept, reject (with a code) or deferred decisions, and an auth token in HELLO. Wire format v2 carries the token in HELLO and the code in REJECT.
* **Exhaustion limits:** `max_pending_connections`, `max_connections_per_address`, `max_auth_token_size`.
* **Packaging:** `msix_transport.dll` with an exported, versioned API (`export.hpp`) and an installable CMake package, consumed by `examples/external_consumer` without vcpkg. The static library remains for in-tree tools and tests.
* **GNS graceful close:** lingering connections now drain (no pending or unacknowledged reliable data) before the listen socket closes. Previously a server shutdown could drop its GOODBYE frames, which the new reconnection test caught.

The layering is unchanged: certificate policy lives in the session layer (which modes a backend must support) and the MsQuic adapter (how they are enforced). Application protocols are untouched by any of it.

## Changes in 0.3 (Assignment 003)

* **Connection-attempt rate limiting:** token buckets per source IP and in total (`TransportConfig::connection_attempts_*`), held in a thread-safe limiter owned by the session layer. Backends that can refuse early declare `BackendCaps::early_attempt_filter` and call `BackendSettings::admit_connection_attempt` before handshake work: MsQuic in its listener callback, before TLS; GNS before `AcceptConnection`. MSix applies the same check on arrival for the other backends.
* **Discovery:** `verify(list, VerifyOptions)` takes several trusted keys (discovery-key rotation) and a rollback floor (`min_issued`).
* **Certificate monitoring:** the MsQuic adapter re-checks the server certificate's expiry every 10 minutes while running.
* **Packaging:** a versioned CPack ZIP (`msix-transport-<version>-windows-x64.zip`); the CMake package refuses Debug consumers of a Release-only package.
* No wire-format change. The layering and the threading model are unchanged.

## Limitations

- **Client authentication is application-level:** an auth token checked by `IConnectionValidator`. There is no mutual TLS (client certificates).
- **Pinned self-signed certificates have no revocation.** Removal from the short-lived signed server list replaces revocation, so exposure is bounded by the list lifetime. A single discovery public key is trusted per `verify()` call.
- **No server certificate hot reload.** Renewal needs a restart, scheduled inside the rotation overlap (SECURITY.md R9).
- **MsQuic (Schannel) needs Windows 11 or Server 2022+.** Windows 10 and Linux need a quictls build (docs/PLATFORM.md).
- **C++ ABI.** Consumers must use MSVC v143+ with the dynamic CRT. There is no C ABI yet.
- **MsQuic datagram size** is fixed at a conservative 1150 bytes rather than following `MaxSendLength`.
- **MsQuic send queueing is invisible to MSix statistics.** Stream send buffering is on, so `backend_pending_bytes` stays near 0 even when data is queued inside MsQuic.
- **Single-threaded `Transport`.** Receive dispatch runs on the owning thread. MsQuic's own protocol work is multi-threaded; GNS and ENet are single-threaded internally.
- **GNS backend:** no adaptive congestion control (fixed pacing at max(512 KB/s, 2 × the bandwidth limit)), no authentication, and `poll()` waits in 250 µs sleep slices because GNS has no receive wait handle.
- **ENet backend:** IPv4 only, no encryption. Comparison only.
- **IPv6** is supported by MsQuic and GNS but was not tested.
- **Benchmarks are single-host simulations**, not internet measurements (BENCHMARK_RESULTS.md).
