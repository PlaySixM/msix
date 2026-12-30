# Integrating the MSix transport

How an external multiplayer application (dedicated server, game-client adapter, tools) consumes `msix_transport`. Updated for **API 0.3** (Assignment 003). Working references:

* **Reference implementation** (`share/msix/examples/reference/` in the package, `examples/external_consumer/` in the repository): a stand-alone CMake project built only against the package. It covers the connection lifecycle, ticket authentication with deferred validation, reliable events, unreliable movement and snapshots, error handling, a retry policy keyed on the disconnect reason, reconnection after server restarts and certificate rotation. `msix_reference demo` runs it end to end, and CTest runs it from the unpacked Release ZIP (`package.release_zip_consumer`) and from an install (`consumer.install_build_run`).
* `examples/echo/`: a minimal server and client as separate processes.

Contents: 1 Get the package · 2 Configure · 3 Server · 4 Client · 5 API contract (stability, ABI, threading, ownership, callbacks, errors) · 6 Backends are interchangeable · 7 Configuration reference · 8 Custom backends · 9 Shipping · 10 Migrating · 11 The reference implementation

## 1. Get the package

### Option A: the versioned Release package (recommended for other teams)

`msix-transport-0.3.1-windows-x64.zip` contains `bin/` (`msix_transport.dll`, `msquic.dll`, `msix_certtool.exe`), `lib/` (the import library and `cmake/msix/`), `include/msix/transport/`, `share/msix/{doc,examples/reference,licenses}` and a README. Verify the published SHA-256, unpack it anywhere (for example `C:\sdk\msix-transport-0.3.1-windows-x64`), then:

```cmake
# your CMakeLists.txt
cmake_minimum_required(VERSION 3.25)
project(my_game_server CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(msix 0.3 CONFIG REQUIRED)
add_executable(my_server server.cpp)
target_link_libraries(my_server PRIVATE msix::transport)
msix_copy_runtime_dlls(my_server)        # copies msix_transport.dll and msquic.dll next to the exe
```

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:\sdk\msix-transport-0.3.1-windows-x64
cmake --build build
```

From a Visual Studio x64 Developer Command Prompt. The Visual Studio generator also works; select the Release or RelWithDebInfo configuration (RelWithDebInfo for debugging, Release for production).

* The package holds **Release binaries only**. Build your project as Release or RelWithDebInfo (dynamic CRT, `/MD`). Since 0.3.1 code that uses the Debug C runtime (`/MDd`, which defines `_DEBUG`) fails to compile against the package with a clear `#error`, whatever the generator or configuration name; a Debug configuration that uses `/MD` is allowed. The check comes from the package's CMake configuration, so consumers that do not use `find_package` (MSBuild projects, other build tools) must ensure the runtime themselves. 0.3.0 did not catch multi-config Debug builds, which then aborted at startup. For true Debug builds, build MSix from source and install its Debug configuration into its own prefix (option B).
* Your project needs no vcpkg and none of MSix's third-party libraries: GameNetworkingSockets, protobuf, OpenSSL and ENet are linked inside `msix_transport.dll`.
* Ship `bin/msix_transport.dll`, `bin/msquic.dll`, the VC++ 2015–2022 x64 runtime and `share/msix/licenses/*`.

### Option B: build and install from source

```bat
scripts\msix.cmd cmake --preset windows-x64
scripts\msix.cmd cmake --build --preset release
scripts\msix.cmd cmake --build --preset debug
scripts\msix.cmd cmake --install build\windows-x64 --config Release --prefix C:\sdk\msix-release
scripts\msix.cmd cmake --install build\windows-x64 --config Debug   --prefix C:\sdk\msix-debug
scripts\make_package.cmd                       (produces dist\msix-transport-<version>-windows-x64.zip and .sha256)
```

**Install each configuration into its own prefix.** Both install `bin/msquic.dll` and `bin/msix_certtool.exe` under the same names, so a shared prefix would hand Release programs a Debug MsQuic. Since 0.3.1 the install refuses a prefix that holds the other configuration, and `find_package` refuses a mixed prefix. (0.3.0's documentation wrongly said both could share one prefix.) Point `CMAKE_PREFIX_PATH` at the prefix that matches the configuration you build.

(MSix developers can also use `add_subdirectory()` on the source tree with the vcpkg toolchain; link `msix::transport` for the DLL or `msix::transport_static`.)

## 2. Configure

Both peers must agree on the channel table, `application_id` and an overlapping `protocol_versions` range. Channel 0 must be reliable, because it also carries MSix control frames.

```cpp
#include <msix/transport/msix_transport.hpp>
using namespace msix::net;

TransportConfig make_config() {
    TransportConfig cfg;                                   // backend = MsQuic by default
    cfg.channels = {
        {Delivery::Reliable,            Priority::Normal},   // 0: RPC, chat, events
        {Delivery::UnreliableSequenced, Priority::High},     // 1: entity snapshots (latest wins)
        {Delivery::Reliable,            Priority::Low},      // 2: bulk data
    };
    cfg.application_id    = 0x4D594741;
    cfg.protocol_versions = {3, 5};
    return cfg;
}
```

Security is on by default (docs/SECURITY.md): servers must have a certificate, and clients must verify the server.

## 3. Server

```cpp
class Game final : public ITransportHandler, public IConnectionValidator {
public:
    explicit Game(Transport& t) : t_(t) {}
    ValidationDecision validate(const ConnectionRequest& r) override {      // before on_connected
        return tickets_.check(r.auth_token) ? ValidationDecision::accept() : ValidationDecision::reject(401);
    }
    void on_connected(ConnectionId id, const ConnectionInfo& info) override { /* spawn player, info.protocol_version */ }
    void on_disconnected(ConnectionId id, const DisconnectInfo& info) override { /* despawn; info.reason */ }
    void on_message(ConnectionId id, ChannelId ch, std::span<const std::byte> payload) override { /* copy & handle */ }
private:
    Transport& t_;
    TicketStore tickets_;
};

int main() {
    TransportConfig cfg = make_config();
    cfg.security.certificate_thumbprint = "BC565F3ED852E4C13848FD70D7889C047D145CAD"; // msix_certtool create
    auto created = Transport::create(cfg);
    if (!created) return 1;
    Transport& t = *created.value();
    if (t.listen({"", 27015}) != ErrorCode::None) return 1;   // CertificateError if the certificate is unusable
    publish_to_discovery(t.certificate_fingerprint());         // SHA-256 for the signed server list

    Game game(t);
    t.set_connection_validator(&game);
    for (;;) {                                                 // fixed-rate tick
        t.poll(game, std::chrono::milliseconds(1));
        simulate_and_replicate(t);                             // t.send(...)
        t.flush();
        sleep_until_next_tick();
    }
}
```

## 4. Client

```cpp
// 1. Get the signed server list from your discovery service (any transport) and verify it
//    with the discovery public keys that ship with the client (active + standby, for rotation).
discovery::VerifyOptions vo;
vo.trusted_public_keys = {kDiscoveryKeyActive, kDiscoveryKeyStandby};
vo.now = discovery::unix_now();
vo.min_issued = load_newest_accepted_issued();   // rollback protection; persist it (SECURITY.md R5)
auto list = discovery::verify(downloaded_text, vo);
if (!list) { /* SignatureInvalid / Expired / StaleData / ParseError: do not use it */ }
save_newest_accepted_issued(list.value().issued);
const auto& server = list.value().servers.at(chosen);

// 2. Connect with the server's certificate pinned and your auth ticket.
auto t = Transport::create(make_config()).value();
ConnectOptions options = server.connect_options();     // pins server.fingerprints
options.auth_token = my_session_ticket;                // opaque, <= max_auth_token_size
auto id = t->connect(server.endpoint, options);        // id valid immediately
// poll() until on_connected(id, ...) or on_disconnected(id, info):
//   AuthenticationFailed  certificate did not match / expired / untrusted (info.detail)
//   RejectedByServer      validator said no (info.application_code)
//   VersionMismatch       info.remote_versions has the server's range
```

A server with a publicly trusted certificate can also be reached without pins: CA mode validates the chain and `identity.server_name`.

## 5. API contract

### Stability

* The supported surface is everything declared in `include/msix/transport/*.hpp`, except `backend.hpp` and `memory_backend.hpp`, which are an *extension* API: stable in intent, but they may change in a minor release while MSix is 0.x.
* Versioning is semantic: `MSIX_TRANSPORT_VERSION_*` in `export.hpp`, and `library_version()` reports the loaded DLL. While the major version is 0, a DLL is compatible only with programs built against the same major **and** minor version (any patch). Since 0.3.1 this is enforced when the program starts: every program built against the DLL imports the ABI tag `msix_transport_abi_<major>_<minor>`, so Windows refuses to start it next to a DLL of another 0.x minor ("entry point not found"). While the major version is 0, a minor bump (0.2 → 0.3) may break source or binary compatibility and is documented in "Migrating"; patch releases never break. From 1.0, breaking changes need a major bump.
* `find_package(msix 0.3)` accepts only 0.3.x (`SameMinorVersion`).
* The wire protocol has its own version (`kWireFormatVersion`, currently 2), checked in the handshake. A server refuses a client on another wire version with `VersionMismatch`. A 0.1 client cannot decode the newer REJECT and reports `MalformedMessage` instead. Since 0.3.1 a server reads only the frozen HELLO prefix (magic and wire version) of a HELLO from another wire format, so future clients get a clean `VersionMismatch` too.

### ABI and toolchain

The DLL interface uses C++ standard-library types, so consumers must use:

* MSVC v143 (Visual Studio 2022) or newer, x64;
* the dynamic CRT, `/MD` for Release and `/MDd` for Debug, matching the DLL (`msix_transport.dll` / `msix_transportd.dll`);
* C++20.

Mixing Debug and Release builds, or the static CRT, is unsupported. A C ABI for other compilers or languages is future work.

### Threading

* A `Transport` is **single-threaded**: call every method from one thread, normally the server tick thread. Different `Transport` instances may live on different threads.
* All callbacks (`ITransportHandler`, `IConnectionValidator`) run **inside `poll()`** on that thread. Exception: `on_connected` for a deferred validation completed outside `poll()` is delivered on the next `poll()`.
* Calling `send()`, `disconnect()`, `connect()` and `complete_validation()` from inside a callback is allowed. Destroying the `Transport` from a callback is not.
* Backends run internal threads (MsQuic workers, the GNS service thread); they never call application code.

### Memory ownership

| Object | Owner / lifetime |
|---|---|
| `Transport` | The `std::unique_ptr` returned by `create()`; destroy it on the owning thread. Destruction closes every connection with a GOODBYE (peers see `RemoteClose`). Data still queued behind a bandwidth limit or backpressure is not drained, and on MsQuic and ENet the linger period is cut short, so call `disconnect()` and keep polling for a moment before destroying a server if the last messages matter (audit A-M1, planned for 0.4). |
| `ITransportHandler` | Yours; passed per `poll()` call, never stored. |
| `IConnectionValidator` | Yours; stored by pointer. It must outlive the `Transport`, or be cleared with `set_connection_validator(nullptr)` first. |
| `send()` payload | Copied before `send()` returns; reuse your buffer immediately. |
| `on_message` payload, `ConnectionRequest::auth_token` | Views valid only for the duration of the callback. Copy what you keep. |
| `ConnectionId` | Plain value, never reused within a `Transport`, so a stale id fails with `UnknownConnection` and cannot reach another player. |
| Strings and vectors in results (`DisconnectInfo::detail`, `ServerList`) | Yours (value types). |

### Callbacks: order and guarantees

* Per `connect()`: exactly one of `on_connected` or `on_disconnected` first; after `on_connected`, exactly one `on_disconnected`.
* Server side: connections that fail before admission (handshake errors, validator rejections, limits) produce **no** callbacks; they are counted in `stats().total_rejected`.
* Messages on a reliable channel arrive in send order. Unreliable sequenced messages arrive in increasing order, with gaps.
* Data a peer sent on **channel 0** before `disconnect()` and already handed to the backend is delivered before its `on_disconnected` (`RemoteClose` with the peer's code). Data on other reliable channels, which use independent streams or lanes, or data still queued behind a bandwidth limit, can be lost at a graceful close. Send end-of-session data on channel 0, or wait for an application-level acknowledgement before disconnecting (audit A-M1, planned for 0.4).
* Data the server sends from `on_connected` may overtake the WELCOME on the client's side. Since 0.3.1 the client delivers such reliable data right after its `on_connected` and drops such unreliable data; in 0.3.0 the client failed the connection with `ProtocolError`.

### Error handling

Fallible calls return `Status` (= `ErrorCode`) or `Result<T>` (`ok()`, `value()`, `error()`). The library throws no exceptions of its own; `std::bad_alloc` can still propagate.

| Code | Returned by | Meaning and reaction |
|---|---|---|
| `NotConnected` | `send` | Handshake not finished; wait for `on_connected`. |
| `UnknownConnection` | `send`, `disconnect`, `connection_stats` | Connection gone; drop the id. |
| `InvalidChannel`, `InvalidArgument` | many | Programming or configuration error (see the log). |
| `MessageTooLarge` | `send` | Split the message or raise the limit on both peers. |
| `QueueFull` | `send` | Backpressure: the peer cannot keep up. Skip optional updates or disconnect it. |
| `AuthenticationUnavailable` | `connect` | No way to verify this server with this backend. Use MsQuic with pins, or opt out for development. |
| `CertificateError` | `listen` | Server certificate missing, invalid, expired or without a private key (details in the log). |
| `InvalidState` | `complete_validation` | Not awaiting validation any more (timed out or already decided). |
| `ParseError`, `SignatureInvalid`, `Expired`, `CryptoFailure` | discovery, certificates | Do not use the data. |
| `BackendFailure`, `AddressResolution`, `AlreadyListening`, `NotStarted`, `Unsupported` | setup calls | Environment problem (see the log). |

Connection-level failures arrive as `DisconnectReason` values (table in section 4 and `types.hpp`). Set `TransportConfig::log` to receive diagnostics; the sink is called on the thread that triggers the message.

## 6. Backends are interchangeable

The application protocol (channels, messages, ordering, sequencing, versions, handshake, error codes, events) is implemented once in the MSix session layer. Switching `cfg.backend` changes no application code. The CTest suites run the same tests against MsQuic, GNS and ENet. What differs is security capability, enforced explicitly:

| | MsQuic (default) | GameNetworkingSockets | ENet |
|---|---|---|---|
| Server certificate pinning / CA validation | yes | no | no |
| Needs `allow_unauthenticated_servers` | no | yes | yes |
| Needs a server certificate | yes | no | no |
| Max unreliable message | 1150 B | 512 KB | MTU-fragmented |

## 7. Configuration reference

| Setting | Default | Notes |
|---|---|---|
| `timeouts.connect` / `handshake` / `idle` | 10 s / 5 s / 10 s | Measured detection of a dead peer with idle = 5 s: MsQuic 5.0 s (BENCHMARK_RESULTS.md). |
| `timeouts.heartbeat` | idle / 3 | Keeps silent connections observable. |
| `timeouts.linger` | 1 s | Upper bound for flushing on graceful close and shutdown. |
| `max_connections` | 1024 | |
| `max_pending_connections` | 128 | Handshakes and deferred validations in flight. When full, the connection that has waited longest for its HELLO is displaced (0.3.1); connections awaiting the validator are never displaced. |
| `max_connections_per_address` | 16 | 0 = unlimited. NAT'd players share an address. Since 0.3.1 it also caps simultaneous handshakes per address at min(8, value), refused with `AddressLimit`. IPv6 addresses count per /64. |
| `max_auth_token_size` | 4096 | |
| `connection_attempts_per_address` | burst 20, then 5/s | Attempt rate per source IP (0.3); `{}` disables it. Raise for large NAT pools. |
| `connection_attempts_total` | burst 1000, then 500/s | Total attempt rate (0.3); the burst should cover all players reconnecting after a restart. |
| `max_reliable_message_size` / `max_unreliable_message_size` | 256 KiB / 1100 B | Keep unreliable ≤ 1100 for every backend. |
| `max_queued_bytes_per_connection` | 4 MiB | `QueueFull` threshold. |
| `bandwidth` | off | Per-connection payload token bucket. |
| `security.*` | secure | See docs/SECURITY.md. |

## 8. Custom backends

Implement `IBackend` (`backend.hpp`) and pass it to `Transport::create(config, std::move(backend))`. The contract:

* deliver every `IBackendSink` callback from `poll()` on the owning thread;
* raise `on_backend_closed` exactly once per handle not closed locally;
* copy frames in `send()`;
* deliver a closing peer's in-flight frames before its close event;
* tolerate `close()` from inside a sink callback;
* declare `BackendCaps::supports_pinning` / `supports_ca_validation` truthfully, and honour `BackendConnectOptions::identity` when declared.

`backends/memory_backend.cpp` is the smallest reference.

## 9. Shipping

* Deploy `msix_transport.dll`, `msquic.dll`, the VC++ 2015–2022 x64 runtime and the licence files from `share/msix/licenses/` (docs/PLATFORM.md).
* Servers: a certificate per server, its fingerprint in the signed server list, and rotation before expiry (docs/SECURITY.md).
* Clients: ship the discovery public key; never ship with `allow_unauthenticated_servers = true`.

## 10. Migrating

### From 0.1 to 0.2

| 0.1 | 0.2 |
|---|---|
| `SecurityConfig::msquic_certificate_thumbprint` | `SecurityConfig::certificate_thumbprint` (+ `certificate_store`) |
| `msquic_skip_certificate_validation = true` (default) | removed; the secure default is to verify (pinned or CA). The development opt-out is `allow_unauthenticated_servers = true` |
| Ephemeral server certificate when none configured | Opt-in: `allow_ephemeral_certificate = true` |
| `connect(endpoint)` | `connect(endpoint, ConnectOptions)`; the old call still compiles and means "no pins" |
| GNS/ENet connected without checks | Need `allow_unauthenticated_servers = true` |
| Wire format 1 | Wire format 2 (auth token in HELLO, code in REJECT); 0.1 and 0.2 peers refuse each other |
| Static library only | `msix::transport` is a DLL; `msix::transport_static` remains for in-tree use |

### From 0.2 to 0.3

Source compatible; **binary incompatible**. Rebuild against the 0.3 package: struct layouts changed and the CMake package accepts only 0.3.x. Step-by-step guide for application teams: MIGRATION_0.2_TO_0.3.md.

| Change | Action |
|---|---|
| New `TransportConfig::connection_attempts_per_address` / `connection_attempts_total`, **on by default** (burst 20, then 5/s per IP; burst 1000, then 500/s in total) | Servers expecting many players behind one address, or load tests from one machine, must raise them or set `{}`. |
| New `TransportStats::total_rate_limited` | Monitor it; a sustained rise means attempts are being refused. |
| New `discovery::verify(list, VerifyOptions)` with several keys and `min_issued` | Switch clients to it and ship two discovery keys (SECURITY.md R1, R5). The single-key overload remains. |
| New `ErrorCode::StaleData` | Returned for rolled-back lists. |
| `BackendSettings::admit_connection_attempt`, `BackendCaps::early_attempt_filter` (extension API) | Custom backends may call the filter before handshake work; otherwise MSix filters on arrival. |
| Running servers log certificate-expiry warnings every 10 minutes | Route `TransportConfig::log` into your monitoring. |
| No wire-format change | 0.2 and 0.3 peers interoperate (wire format 2). |

### From 0.3.0 to 0.3.1

A patch release: source and binary compatible, wire format unchanged. Programs built against 0.3.0 run with the 0.3.1 DLL. Programs built against 0.3.1 need the 0.3.1 (or later 0.3.x) DLL. Details: RELEASE_NOTES_0.3.1.md.

| Change | Action |
|---|---|
| Handshakes per address capped at min(8, `max_connections_per_address`), counting connections still awaiting the validator; stalled handshakes displaced when `max_pending_connections` is full; deferred validations limited to half the pending slots (and half the per-address cap); IPv6 limits per /64 plus a looser bucket per /48 | The cap of 8 simultaneous handshakes per address cannot be raised; only `max_connections_per_address = 0` removes it, and with it every per-address limit. Players beyond it get `AddressLimit` and retry after backoff. Validators should reject malformed tokens synchronously and defer only plausible ones. |
| Data that overtakes WELCOME is kept (reliable) or dropped (unreliable) instead of failing the connection | None. Sending to new players from `on_connected` is now safe on every backend. |
| Lists larger than `discovery::kMaxSignedListBytes` (64 MiB) are refused | None for lists `sign()` produced. |
| `msix_certtool sign` defaults to 6 h; above 24 h needs `--force` | Update operator scripts. |
| `MSIX_MSQUIC_MAX_ACK_DELAY_MS` / `MSIX_GNS_POLL_SLICE_US` are ignored by the DLL | Remove them; they were never supported settings. |
| Code using the other C runtime than the install (Debug runtime against a Release package, or the reverse), and mixed Debug/Release install prefixes, are refused | Build RelWithDebInfo to debug; install each configuration into its own prefix. |
| Programs that delay-load `msix_transport.dll` skip the load-time ABI check | Call `msix::net::verify_dll_abi()` before any other MSix function. |

## 11. The reference implementation

`share/msix/examples/reference/` (repository: `examples/external_consumer/`) is the recommended starting point. It is engine-independent and keeps everything an application owns in three headers:

| File | Shows |
|---|---|
| `protocol.hpp` | Channel roles (reliable events, unreliable movement, unreliable snapshots); explicit little-endian serialisation with bounds checks; protocol v1/v2 differences negotiated per connection. |
| `reference_server.hpp` | Certificate configuration and fingerprint publishing; an `IConnectionValidator` that **defers** to an asynchronous account-service ticket check and completes it with `complete_validation`; a fixed-rate tick (poll → account answers → 30 Hz snapshot → flush); join, leave and chat broadcasts; per-connection protocol versions; kicking peers that send invalid application messages; graceful shutdown with a close code. |
| `reference_client.hpp` | A state machine (Discovering → Connecting → Playing → Backoff → …); signed-list verification with rotation keys and rollback protection; pinned connect with the ticket; **`retry_policy()`**, which maps each `DisconnectReason` and application code to: no retry, backoff, or rediscover; exponential backoff with jitter; 30 Hz unreliable movement; reliable chat. |
| `main.cpp` | `demo`: five phases with checks: setup, join (including a forged ticket and a forged list), server restart with automatic reconnection, certificate rotation with rediscovery, and graceful quit. |

Build and run against the package:

```bat
cmake -S share\msix\examples\reference -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=%CD%
cmake --build build
build\msix_reference.exe demo
```

(The demo creates a short-lived certificate in `CurrentUser\My` and removes it on exit.)
