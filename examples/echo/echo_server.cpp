// Minimal MSix server: accepts clients and echoes every message back.
//   echo_server [--backend msquic|gns|enet] [--port 27015] [--thumbprint <sha1>]
//               [--dev-certificate 1] [--ready-file path] [--stop-event name]
// MsQuic needs a server certificate: --thumbprint selects one from CurrentUser\My
// (create one with `msix_certtool create`), --dev-certificate 1 generates a throwaway
// one for development. The SHA-256 fingerprint printed at start-up is what clients pin.
#include "msix/transport/msix_transport.hpp"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

using namespace msix::net;

namespace {

// Both peers must declare identical channel layouts.
TransportConfig make_config(BackendKind backend) {
    TransportConfig cfg;
    cfg.backend = backend;
    cfg.channels = {
        {Delivery::Reliable, Priority::Normal},            // 0: events / chat / RPC
        {Delivery::UnreliableSequenced, Priority::High},   // 1: state snapshots
    };
    cfg.application_id = 0x4543484F; // "ECHO"
    cfg.protocol_versions = {1, 2};  // this build speaks versions 1..2
    cfg.log = [](LogLevel, std::string_view m) { std::printf("[transport] %.*s\n", static_cast<int>(m.size()), m.data()); };
    return cfg;
}

class Echo final : public ITransportHandler {
public:
    explicit Echo(Transport& t) : t_(t) {}
    void on_connected(ConnectionId id, const ConnectionInfo& info) override {
        std::printf("client %llu connected from %s (protocol v%u)\n", static_cast<unsigned long long>(id.value),
                    info.remote.to_string().c_str(), info.protocol_version);
    }
    void on_disconnected(ConnectionId id, const DisconnectInfo& info) override {
        std::printf("client %llu disconnected: %s (code %u)\n", static_cast<unsigned long long>(id.value),
                    std::string(to_string(info.reason)).c_str(), info.application_code);
    }
    void on_message(ConnectionId id, ChannelId channel, std::span<const std::byte> payload) override {
        (void)t_.send(id, channel, payload);
    }

private:
    Transport& t_;
};

} // namespace

int main(int argc, char** argv) {
    BackendKind backend = BackendKind::MsQuic;
    std::uint16_t port = 27015;
    std::string ready_file, stop_event;
    TransportConfig cfg = make_config(backend);
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--backend" && !parse_backend_kind(v, backend)) return 2;
        if (k == "--port") port = static_cast<std::uint16_t>(std::atoi(v.c_str()));
        if (k == "--ready-file") ready_file = v;
        if (k == "--stop-event") stop_event = v;
        if (k == "--thumbprint") cfg.security.certificate_thumbprint = v;
        if (k == "--dev-certificate") cfg.security.allow_ephemeral_certificate = v == "1";
    }
    cfg.backend = backend;
    auto t = Transport::create(cfg);
    if (!t) {
        std::fprintf(stderr, "create failed: %s\n", std::string(to_string(t.error())).c_str());
        return 1;
    }
    if (auto st = t.value()->listen({"", port}); st != ErrorCode::None) {
        std::fprintf(stderr, "listen failed: %s\n", std::string(to_string(st)).c_str());
        return 1;
    }
    const auto fingerprint = t.value()->certificate_fingerprint();
    std::printf("echo server (%s) listening on port %u, certificate sha256 %s\n", std::string(to_string(backend)).c_str(),
                t.value()->bound_port(), fingerprint ? fingerprint->to_string().c_str() : "(none: unauthenticated backend)");
    // Ready file for tests: line 1 = port, line 2 = fingerprint or "-".
    if (!ready_file.empty())
        std::ofstream(ready_file) << t.value()->bound_port() << '\n' << (fingerprint ? fingerprint->to_string() : "-") << '\n';
    HANDLE stop = stop_event.empty() ? nullptr : CreateEventA(nullptr, TRUE, FALSE, stop_event.c_str());

    Echo handler(*t.value());
    while (stop == nullptr || WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        t.value()->poll(handler, std::chrono::milliseconds(1)); // receive + dispatch
        t.value()->flush();                                    // end of tick: push batched data
    }
    if (stop != nullptr) CloseHandle(stop);
    return 0;
}
