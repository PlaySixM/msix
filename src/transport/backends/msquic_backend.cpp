// MsQuic backend (comparison candidate).
//
// Mapping:
//   * Reliable channel k (k-th reliable entry of the channel table) = the k-th
//     unidirectional stream opened by each side; frames on a stream are prefixed
//     with a little-endian u32 length. Each side sends on its own streams, so
//     neither side waits for the other to open a stream.
//   * Unreliable frames = QUIC DATAGRAM frames (RFC 9221), never fragmented.
//
// Threading rules (MsQuic runs callbacks on its own worker threads):
//   * Callbacks only update atomics, free send buffers and append to a
//     mutex-protected event queue. They never take a lock while calling MsQuic.
//   * Only the owning thread calls MsQuic APIs on connection and send-stream
//     handles, including ConnectionClose/StreamClose, which it performs when it
//     consumes the SHUTDOWN_COMPLETE events. Handles therefore stay valid for every
//     owning-thread call without holding a lock across MsQuic calls (several MsQuic
//     calls block on the worker thread, which would otherwise deadlock).
//   * Peer-opened receive streams are closed in their own SHUTDOWN_COMPLETE
//     callback; the owning thread never touches them.
#include "backend_factories.hpp"
#include "../src/platform/cert_store.hpp"
#include "../src/platform/crypto.hpp"
#include "net_util.hpp"

#include "../src/experiment.hpp"
#include "../src/log.hpp"

#include <msquic.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <variant>
#include <vector>

namespace msix::net {
namespace {

using Clock = std::chrono::steady_clock;

constexpr char kAlpn[] = "msix/1";
constexpr std::int64_t kMaxOutstandingBytes = 8ll * 1024 * 1024;

std::mutex g_api_mutex;
int g_api_refs = 0;
const QUIC_API_TABLE* g_api = nullptr;

const QUIC_API_TABLE* api_acquire() {
    std::lock_guard lock(g_api_mutex);
    if (g_api_refs == 0 && QUIC_FAILED(MsQuicOpen2(&g_api))) return nullptr;
    ++g_api_refs;
    return g_api;
}

void api_release() {
    std::lock_guard lock(g_api_mutex);
    if (--g_api_refs == 0) {
        MsQuicClose(g_api);
        g_api = nullptr;
    }
}

/// Heap block holding one outgoing buffer; freed when MsQuic reports completion.
struct SendBlock {
    QUIC_BUFFER buffer;
    std::uint32_t accounted;
    std::byte data[1];

    static SendBlock* make(std::size_t prefix, std::span<const std::byte> frame) {
        const std::size_t total = prefix + frame.size();
        void* mem = ::operator new(offsetof(SendBlock, data) + std::max<std::size_t>(total, 1));
        auto* b = static_cast<SendBlock*>(mem);
        b->buffer.Length = static_cast<std::uint32_t>(total);
        b->buffer.Buffer = reinterpret_cast<std::uint8_t*>(b->data);
        b->accounted = static_cast<std::uint32_t>(total);
        if (prefix == 4) {
            const auto n = static_cast<std::uint32_t>(frame.size());
            for (int i = 0; i < 4; ++i) b->data[i] = static_cast<std::byte>((n >> (8 * i)) & 0xFF);
        }
        if (!frame.empty()) std::memcpy(b->data + prefix, frame.data(), frame.size());
        return b;
    }
    static void destroy(SendBlock* b) { ::operator delete(b); }
};

class MsQuicBackend;
struct StreamCtx;

struct ConnCtx {
    MsQuicBackend* backend = nullptr;
    BackendHandle handle = 0;
    bool incoming = false;
    HQUIC conn = nullptr;

    // Shared with callbacks.
    std::atomic<bool> connected{false};
    std::atomic<int> linger_pending{0};
    std::atomic<std::int64_t> outstanding{0};
    std::atomic<std::uint32_t> max_datagram{0};

    // Owning thread only.
    bool locally_closed = false;    ///< close() called or closure reported: suppress events.
    bool shutdown_requested = false;
    bool released = false;          ///< ConnectionClose done.
    bool lingering = false;
    std::uint32_t close_code = 0;
    Clock::time_point linger_deadline;
    std::vector<HQUIC> send_streams;      ///< index = reliable channel ordinal
    std::vector<StreamCtx*> send_ctx;

    // Client server-verification state. Written before ConnectionStart, read by the
    // PEER_CERTIFICATE_RECEIVED callback; `auth_error` is written by that callback
    // and read by later callbacks of the same connection (serialised by MsQuic).
    std::vector<CertificateFingerprint> pins;
    std::string auth_error;
    std::atomic<bool> auth_failed{false};
};

/// Client verification modes; each needs differently flagged credentials.
enum class ClientMode : int { Pinned = 0, CertificateAuthority = 1, Unauthenticated = 2 };

struct StreamCtx {
    ConnCtx* conn = nullptr;   ///< Valid while the stream exists (connection outlives its streams).
    bool send_side = false;
    std::uint8_t channel = 0;
    std::vector<std::byte> rx;
    std::size_t rx_off = 0;
    bool broken = false;       ///< An oversized frame was seen: ignore the rest of the stream.
};

struct EvConnected { BackendHandle h; bool incoming; Endpoint remote; };
struct EvClosed { BackendHandle h; BackendCloseInfo info; bool abort; };
struct EvFrame { BackendHandle h; bool reliable; std::vector<std::byte> bytes; };
struct EvLingerDone { BackendHandle h; };
struct EvSendStreamDone { BackendHandle h; HQUIC stream; };
struct EvReleased { BackendHandle h; };
using Event = std::variant<EvConnected, EvClosed, EvFrame, EvLingerDone, EvSendStreamDone, EvReleased>;

class MsQuicBackend final : public IBackend {
public:
    ~MsQuicBackend() override { stop(); }

    BackendKind kind() const noexcept override { return BackendKind::MsQuic; }
    BackendCaps caps() const noexcept override {
        BackendCaps c;
        c.encrypted = true;               // TLS 1.3
        c.authenticates_server = true;    // pinned fingerprints or CA chain (TLS 1.3)
        c.supports_pinning = true;
        c.supports_ca_validation = true;
        c.early_attempt_filter = true;    // refused in the listener callback, before TLS
        c.independent_reliable_channels = true;
        c.native_priorities = true;
        c.ipv6 = true;
        c.max_unreliable_frame = 1150;    // conservative floor of MaxSendLength at the default 1288 MTU
        c.max_reliable_frame = 64u * 1024 * 1024;
        return c;
    }

    Status start(const BackendSettings& s) override {
        settings_ = s;
        log_ = detail::Logger(s.log, s.log_level);
        for (std::size_t i = 0; i < s.channels.size(); ++i) {
            if (s.channels[i].delivery == Delivery::Reliable) {
                reliable_ordinal_.push_back(static_cast<int>(reliable_channels_.size()));
                reliable_channels_.push_back(static_cast<std::uint8_t>(i));
            } else {
                reliable_ordinal_.push_back(-1);
            }
        }
        api_ = api_acquire();
        if (api_ == nullptr) {
            log_.error("MsQuicOpen2 failed");
            return ErrorCode::BackendFailure;
        }
        const QUIC_REGISTRATION_CONFIG reg{"msix", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
        if (QUIC_FAILED(api_->RegistrationOpen(&reg, &registration_))) {
            log_.error("RegistrationOpen failed");
            return ErrorCode::BackendFailure;
        }
        return ErrorCode::None;
    }

    Status listen(const Endpoint& local, std::uint16_t& bound) override {
        if (listener_ != nullptr) return ErrorCode::AlreadyListening;
        // Every failure below undoes what was opened, so listen() can be retried (for
        // example on another port) and stop() never waits on a leaked configuration,
        // which would hold a registration reference forever (audit finding A-M4).
        if (const Status st = open_server_configuration(); st != ErrorCode::None) {
            close_server_configuration();
            return st;
        }
        QUIC_ADDR addr{};
        if (!local.host.empty()) {
            int len = 0;
            const auto ss = detail::resolve(local, AF_UNSPEC, true, &len);
            if (!ss) {
                close_server_configuration();
                return ErrorCode::AddressResolution;
            }
            std::memcpy(&addr, &*ss, std::min<std::size_t>(sizeof addr, static_cast<std::size_t>(len)));
        } else {
            QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_UNSPEC);
        }
        QuicAddrSetPort(&addr, local.port);
        if (QUIC_FAILED(api_->ListenerOpen(registration_, listener_cb, this, &listener_))) {
            listener_ = nullptr;
            close_server_configuration();
            return ErrorCode::BackendFailure;
        }
        const QUIC_BUFFER alpn = alpn_buffer();
        if (QUIC_FAILED(api_->ListenerStart(listener_, &alpn, 1, &addr))) {
            log_.error("ListenerStart failed on port {}", local.port);
            api_->ListenerClose(listener_);
            listener_ = nullptr;
            close_server_configuration();
            return ErrorCode::BackendFailure;
        }
        QUIC_ADDR actual{};
        std::uint32_t len = sizeof actual;
        bound = QUIC_SUCCEEDED(api_->GetParam(listener_, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &len, &actual))
                    ? QuicAddrGetPort(&actual)
                    : local.port;
        return ErrorCode::None;
    }

    Result<BackendHandle> connect(const Endpoint& remote, const BackendConnectOptions& options) override {
        const ClientMode mode = !options.identity.pinned_sha256.empty() ? ClientMode::Pinned
                                : options.allow_unauthenticated       ? ClientMode::Unauthenticated
                                                                      : ClientMode::CertificateAuthority;
        HQUIC config = client_configuration(mode);
        if (config == nullptr) return ErrorCode::BackendFailure;
        auto ctx = std::make_unique<ConnCtx>();
        ctx->backend = this;
        ctx->incoming = false;
        ctx->pins = options.identity.pinned_sha256;
        ConnCtx* raw = ctx.get();
        {
            std::lock_guard lock(mutex_);
            raw->handle = next_handle_++;
            conns_[raw->handle] = std::move(ctx);
        }
        HQUIC c = nullptr;
        if (QUIC_FAILED(api_->ConnectionOpen(registration_, conn_cb, raw, &c))) {
            erase(raw->handle);
            return ErrorCode::BackendFailure;
        }
        raw->conn = c;
        // The server name is checked against the certificate in CA mode and sent as SNI.
        const std::string& name = options.identity.server_name.empty() ? remote.host : options.identity.server_name;
        if (name != remote.host) {
            // Connect to the endpoint address while validating `name`.
            int len = 0;
            const auto ss = detail::resolve(remote, AF_UNSPEC, false, &len);
            QUIC_ADDR addr{};
            if (!ss) {
                api_->ConnectionClose(c);
                erase(raw->handle);
                return ErrorCode::AddressResolution;
            }
            std::memcpy(&addr, &*ss, std::min<std::size_t>(sizeof addr, static_cast<std::size_t>(len)));
            api_->SetParam(c, QUIC_PARAM_CONN_REMOTE_ADDRESS, sizeof addr, &addr);
        }
        if (QUIC_FAILED(api_->ConnectionStart(c, config, QUIC_ADDRESS_FAMILY_UNSPEC, name.c_str(), remote.port))) {
            api_->ConnectionClose(c); // no callbacks follow a failed start
            erase(raw->handle);
            return ErrorCode::BackendFailure;
        }
        return raw->handle;
    }

    BackendSendResult send(BackendHandle handle, std::uint8_t channel, bool reliable,
                           std::span<const std::byte> frame) override {
        ConnCtx* ctx = find(handle);
        if (ctx == nullptr || ctx->locally_closed || ctx->shutdown_requested || ctx->released)
            return BackendSendResult::InvalidHandle;
        if (reliable) {
            const int ord = channel < reliable_ordinal_.size() ? reliable_ordinal_[channel] : -1;
            if (ord < 0 || static_cast<std::size_t>(ord) >= ctx->send_streams.size() || ctx->send_streams[ord] == nullptr)
                return BackendSendResult::Failed;
            if (ctx->outstanding.load(std::memory_order_relaxed) > kMaxOutstandingBytes) return BackendSendResult::WouldBlock;
            SendBlock* b = SendBlock::make(4, frame);
            ctx->outstanding += b->accounted;
            if (QUIC_FAILED(api_->StreamSend(ctx->send_streams[ord], &b->buffer, 1, QUIC_SEND_FLAG_NONE, b))) {
                ctx->outstanding -= b->accounted;
                SendBlock::destroy(b);
                return BackendSendResult::Failed;
            }
            return BackendSendResult::Ok;
        }
        const std::uint32_t max = ctx->max_datagram.load(std::memory_order_relaxed);
        if (max == 0) return BackendSendResult::Failed;
        if (frame.size() > max) return BackendSendResult::TooLarge;
        SendBlock* b = SendBlock::make(0, frame);
        if (QUIC_FAILED(api_->DatagramSend(ctx->conn, &b->buffer, 1, QUIC_SEND_FLAG_NONE, b))) {
            SendBlock::destroy(b);
            return BackendSendResult::Failed;
        }
        return BackendSendResult::Ok;
    }

    void flush(BackendHandle) override {} // MsQuic sends as soon as its worker runs.
    void flush_all() override {}

    void close(BackendHandle handle, std::uint32_t code, bool linger) override {
        ConnCtx* ctx = find(handle);
        if (ctx == nullptr || ctx->locally_closed) return;
        ctx->locally_closed = true;
        if (ctx->shutdown_requested || ctx->released) return;
        const auto open_streams = static_cast<int>(
            std::count_if(ctx->send_streams.begin(), ctx->send_streams.end(), [](HQUIC s) { return s != nullptr; }));
        if (linger && ctx->connected.load() && open_streams > 0) {
            // Graceful: FIN every send stream, then shut the connection down once the
            // peer has acknowledged all stream data (SEND_SHUTDOWN_COMPLETE) or the
            // linger deadline passes.
            ctx->lingering = true;
            ctx->close_code = code;
            ctx->linger_deadline = Clock::now() + settings_.timeouts.linger;
            ctx->linger_pending = open_streams;
            for (HQUIC s : ctx->send_streams) {
                if (s == nullptr) continue;
                if (QUIC_FAILED(api_->StreamShutdown(s, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0)) &&
                    ctx->linger_pending.fetch_sub(1) == 1)
                    finish_linger(*ctx);
            }
            return;
        }
        shutdown_connection(*ctx, code);
    }

    void poll(IBackendSink& sink, std::chrono::microseconds max_wait) override {
        std::deque<Event> events;
        {
            std::unique_lock lock(mutex_);
            if (queue_.empty() && max_wait.count() > 0) cv_.wait_for(lock, max_wait, [&] { return !queue_.empty(); });
            events.swap(queue_);
        }
        for (auto& e : events) dispatch(&sink, e);
        expire_lingering();
        check_certificate_expiry();
    }

    void link_metrics(BackendHandle handle, LinkMetrics& out) override {
        ConnCtx* ctx = find(handle);
        if (ctx == nullptr || ctx->released) return;
        QUIC_STATISTICS_V2 st{};
        std::uint32_t len = sizeof st;
        if (QUIC_FAILED(api_->GetParam(ctx->conn, QUIC_PARAM_CONN_STATISTICS_V2, &len, &st))) return;
        out.rtt_us = st.Rtt;
        if (st.SendTotalPackets > 0) {
            const auto lost = st.SendSuspectedLostPackets >= st.SendSpuriousLostPackets
                                  ? st.SendSuspectedLostPackets - st.SendSpuriousLostPackets
                                  : 0;
            out.packet_loss = static_cast<double>(lost) / static_cast<double>(st.SendTotalPackets);
        }
        out.backend_pending_bytes = ctx->outstanding.load();
        out.send_rate_bytes_per_second = -1;
        out.wire_bytes_sent = static_cast<std::int64_t>(st.SendTotalBytes);
        out.wire_bytes_received = static_cast<std::int64_t>(st.RecvTotalBytes);
    }

    void stop() override {
        if (api_ == nullptr) return;
        if (listener_ != nullptr) {
            api_->ListenerClose(listener_); // blocks until the listener has stopped
            listener_ = nullptr;
        }
        std::vector<ConnCtx*> all;
        {
            std::lock_guard lock(mutex_);
            for (auto& [h, c] : conns_) all.push_back(c.get());
        }
        for (ConnCtx* c : all) {
            c->locally_closed = true;
            c->lingering = false;
            shutdown_connection(*c, 0);
        }
        // Consume events until every connection has been released (bounded wait).
        const auto until = Clock::now() + std::chrono::seconds(3);
        for (;;) {
            std::deque<Event> events;
            {
                std::unique_lock lock(mutex_);
                if (queue_.empty()) cv_.wait_for(lock, std::chrono::milliseconds(10));
                events.swap(queue_);
            }
            for (auto& e : events) dispatch(nullptr, e);
            std::lock_guard lock(mutex_);
            if (conns_.empty() || Clock::now() >= until) break;
        }
        // Anything left did not complete shutdown in time: close it forcibly.
        std::vector<std::unique_ptr<ConnCtx>> leftovers;
        {
            std::lock_guard lock(mutex_);
            for (auto& [h, c] : conns_) leftovers.push_back(std::move(c));
            conns_.clear();
        }
        for (auto& c : leftovers) release(*c);
        if (server_config_ != nullptr) api_->ConfigurationClose(server_config_);
        server_config_ = nullptr;
        for (HQUIC& cfg : client_configs_) {
            if (cfg != nullptr) api_->ConfigurationClose(cfg);
            cfg = nullptr;
        }
        if (registration_ != nullptr) api_->RegistrationClose(registration_); // blocks until children are closed
        registration_ = nullptr;
        {
            std::lock_guard lock(mutex_);
            queue_.clear(); // events of force-closed connections
        }
        cert_.reset();
        api_release();
        api_ = nullptr;
    }

    // ---- callbacks (MsQuic worker threads) -----------------------------------

    static QUIC_STATUS QUIC_API listener_cb(HQUIC, void* context, QUIC_LISTENER_EVENT* ev) {
        auto* self = static_cast<MsQuicBackend*>(context);
        if (ev->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) return QUIC_STATUS_SUCCESS;
        // Connection-attempt rate limit: refuse before any TLS work is done.
        if (self->settings_.admit_connection_attempt) {
            const Endpoint remote = detail::to_endpoint(reinterpret_cast<const sockaddr*>(ev->NEW_CONNECTION.Info->RemoteAddress));
            if (!self->settings_.admit_connection_attempt(remote)) return QUIC_STATUS_CONNECTION_REFUSED;
        }
        auto ctx = std::make_unique<ConnCtx>();
        ctx->backend = self;
        ctx->incoming = true;
        ctx->conn = ev->NEW_CONNECTION.Connection;
        ConnCtx* raw = ctx.get();
        {
            std::lock_guard lock(self->mutex_);
            raw->handle = self->next_handle_++;
            self->conns_[raw->handle] = std::move(ctx);
        }
        self->api_->SetCallbackHandler(raw->conn, reinterpret_cast<void*>(conn_cb), raw);
        const QUIC_STATUS st = self->api_->ConnectionSetConfiguration(raw->conn, self->server_config_);
        if (QUIC_FAILED(st)) {
            self->erase(raw->handle);
            return st; // MsQuic closes the rejected connection itself
        }
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API conn_cb(HQUIC conn, void* context, QUIC_CONNECTION_EVENT* ev) {
        auto* ctx = static_cast<ConnCtx*>(context);
        MsQuicBackend* self = ctx->backend;
        switch (ev->Type) {
        case QUIC_CONNECTION_EVENT_CONNECTED: {
            QUIC_ADDR addr{};
            std::uint32_t len = sizeof addr;
            Endpoint remote;
            if (QUIC_SUCCEEDED(self->api_->GetParam(conn, QUIC_PARAM_CONN_REMOTE_ADDRESS, &len, &addr)))
                remote = detail::to_endpoint(reinterpret_cast<const sockaddr*>(&addr));
            ctx->connected = true;
            self->push(EvConnected{ctx->handle, ctx->incoming, std::move(remote)});
            break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED:
            ctx->max_datagram = ev->DATAGRAM_STATE_CHANGED.SendEnabled ? ev->DATAGRAM_STATE_CHANGED.MaxSendLength : 0u;
            break;
        case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
            const QUIC_BUFFER* b = ev->DATAGRAM_RECEIVED.Buffer;
            const auto* p = reinterpret_cast<const std::byte*>(b->Buffer);
            self->push(EvFrame{ctx->handle, false, std::vector<std::byte>(p, p + b->Length)});
            break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED: {
            const auto state = ev->DATAGRAM_SEND_STATE_CHANGED.State;
            // SENT is the earliest point the buffer may be released; CANCELED means it
            // was never sent. Later states (ACKNOWLEDGED, LOST_*) only report the pointer.
            if (state == QUIC_DATAGRAM_SEND_SENT || state == QUIC_DATAGRAM_SEND_CANCELED)
                SendBlock::destroy(static_cast<SendBlock*>(ev->DATAGRAM_SEND_STATE_CHANGED.ClientContext));
            break;
        }
        case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
            HQUIC stream = ev->PEER_STREAM_STARTED.Stream;
            std::uint64_t id = 0;
            std::uint32_t len = sizeof id;
            self->api_->GetParam(stream, QUIC_PARAM_STREAM_ID, &len, &id);
            const std::uint64_t ordinal = id >> 2;
            const bool unidirectional = (id & 0x2) != 0;
            if (!unidirectional || ordinal >= self->reliable_channels_.size()) {
                self->api_->SetCallbackHandler(stream, reinterpret_cast<void*>(reject_stream_cb), nullptr);
                self->api_->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
                break;
            }
            auto* sctx = new StreamCtx;
            sctx->conn = ctx;
            sctx->send_side = false;
            sctx->channel = self->reliable_channels_[ordinal];
            self->api_->SetCallbackHandler(stream, reinterpret_cast<void*>(stream_cb), sctx);
            break;
        }
        case QUIC_CONNECTION_EVENT_PEER_CERTIFICATE_RECEIVED:
            // Pinned mode only (the other client modes do not request this event).
            return self->verify_pinned_certificate(*ctx, ev->PEER_CERTIFICATE_RECEIVED.Certificate);
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
            BackendCloseInfo info;
            const QUIC_STATUS st = ev->SHUTDOWN_INITIATED_BY_TRANSPORT.Status;
            if (!ctx->incoming && (ctx->auth_failed.load() || is_certificate_failure(st))) {
                info.kind = BackendCloseKind::AuthenticationFailed;
                info.detail = ctx->auth_failed.load()
                                  ? ctx->auth_error
                                  : std::format("server certificate rejected by TLS (status 0x{:08X})", static_cast<std::uint32_t>(st));
            } else if (!ctx->connected.load()) {
                info.kind = BackendCloseKind::ConnectFailed;
            } else if (st == QUIC_STATUS_CONNECTION_IDLE || st == QUIC_STATUS_CONNECTION_TIMEOUT) {
                info.kind = BackendCloseKind::TimedOut;
            } else {
                info.kind = BackendCloseKind::LocalProblem;
            }
            if (info.detail.empty())
                info.detail = std::format("transport shutdown, status 0x{:08X}", static_cast<std::uint32_t>(st));
            self->push(EvClosed{ctx->handle, std::move(info), false});
            break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
            BackendCloseInfo info;
            info.kind = ctx->connected.load() ? BackendCloseKind::RemoteClosed : BackendCloseKind::ConnectFailed;
            info.code = static_cast<std::uint32_t>(ev->SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
            self->push(EvClosed{ctx->handle, std::move(info), false});
            break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
            if (!ev->SHUTDOWN_COMPLETE.AppCloseInProgress) self->push(EvReleased{ctx->handle});
            break;
        default: break;
        }
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API stream_cb(HQUIC stream, void* context, QUIC_STREAM_EVENT* ev) {
        auto* s = static_cast<StreamCtx*>(context);
        ConnCtx* ctx = s->conn;
        MsQuicBackend* self = ctx->backend;
        switch (ev->Type) {
        case QUIC_STREAM_EVENT_RECEIVE:
            self->on_stream_data(*s, ev->RECEIVE.Buffers, ev->RECEIVE.BufferCount);
            break;
        case QUIC_STREAM_EVENT_SEND_COMPLETE: {
            auto* b = static_cast<SendBlock*>(ev->SEND_COMPLETE.ClientContext);
            ctx->outstanding -= b->accounted;
            SendBlock::destroy(b);
            break;
        }
        case QUIC_STREAM_EVENT_SEND_SHUTDOWN_COMPLETE:
            if (s->send_side && ctx->linger_pending.fetch_sub(1) == 1) self->push(EvLingerDone{ctx->handle});
            break;
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
            if (s->send_side) {
                // The owning thread closes send streams (it may be using the handle).
                if (!ev->SHUTDOWN_COMPLETE.AppCloseInProgress) self->push(EvSendStreamDone{ctx->handle, stream});
            } else {
                if (!ev->SHUTDOWN_COMPLETE.AppCloseInProgress) self->api_->StreamClose(stream);
                delete s;
            }
            break;
        default: break;
        }
        return QUIC_STATUS_SUCCESS;
    }

    /// Handler for streams nobody owns any more (rejected peer streams, force-closed
    /// send streams): frees send buffers and closes the stream when it completes.
    static QUIC_STATUS QUIC_API reject_stream_cb(HQUIC stream, void*, QUIC_STREAM_EVENT* ev) {
        if (ev->Type == QUIC_STREAM_EVENT_SEND_COMPLETE)
            SendBlock::destroy(static_cast<SendBlock*>(ev->SEND_COMPLETE.ClientContext));
        else if (ev->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE && !ev->SHUTDOWN_COMPLETE.AppCloseInProgress)
            g_api->StreamClose(stream);
        return QUIC_STATUS_SUCCESS;
    }

private:
    static QUIC_BUFFER alpn_buffer() {
        return QUIC_BUFFER{static_cast<std::uint32_t>(sizeof kAlpn - 1),
                           reinterpret_cast<std::uint8_t*>(const_cast<char*>(kAlpn))};
    }

    ConnCtx* find(BackendHandle h) {
        std::lock_guard lock(mutex_);
        auto it = conns_.find(h);
        return it == conns_.end() ? nullptr : it->second.get();
    }

    void erase(BackendHandle h) {
        std::unique_ptr<ConnCtx> dead;
        std::lock_guard lock(mutex_);
        if (auto it = conns_.find(h); it != conns_.end()) {
            dead = std::move(it->second);
            conns_.erase(it);
        }
    }

    void push(Event e) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(e));
        }
        cv_.notify_one();
    }

    // Worker thread: reassemble length-prefixed frames of one receive stream.
    void on_stream_data(StreamCtx& s, const QUIC_BUFFER* bufs, std::uint32_t count) {
        if (s.broken) return; // connection is being closed; do not resume parsing mid-stream
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto* p = reinterpret_cast<const std::byte*>(bufs[i].Buffer);
            s.rx.insert(s.rx.end(), p, p + bufs[i].Length);
        }
        for (;;) {
            const std::size_t avail = s.rx.size() - s.rx_off;
            if (avail < 4) break;
            std::uint32_t n = 0;
            for (int i = 0; i < 4; ++i)
                n |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(s.rx[s.rx_off + i])) << (8 * i);
            if (n > settings_.max_reliable_frame) {
                push(EvClosed{s.conn->handle, {BackendCloseKind::LocalProblem, 0, "stream frame exceeds maximum size"}, true});
                s.rx.clear();
                s.rx_off = 0;
                s.broken = true;
                return;
            }
            if (avail < 4 + static_cast<std::size_t>(n)) break;
            const auto* begin = s.rx.data() + s.rx_off + 4;
            push(EvFrame{s.conn->handle, true, std::vector<std::byte>(begin, begin + n)});
            s.rx_off += 4 + n;
        }
        if (s.rx_off > 0 && (s.rx_off == s.rx.size() || s.rx_off > 64 * 1024)) {
            s.rx.erase(s.rx.begin(), s.rx.begin() + static_cast<std::ptrdiff_t>(s.rx_off));
            s.rx_off = 0;
        }
    }

    // Owning thread. `sink` is null during stop().
    void dispatch(IBackendSink* sink, Event& e) {
        if (auto* c = std::get_if<EvConnected>(&e)) {
            ConnCtx* ctx = find(c->h);
            if (ctx == nullptr || ctx->locally_closed || ctx->released) return;
            open_send_streams(*ctx);
            if (sink != nullptr) sink->on_backend_connected(c->h, c->incoming, c->remote);
        } else if (auto* f = std::get_if<EvFrame>(&e)) {
            ConnCtx* ctx = find(f->h);
            if (ctx != nullptr && !ctx->locally_closed && sink != nullptr) sink->on_backend_frame(f->h, f->reliable, f->bytes);
        } else if (auto* cl = std::get_if<EvClosed>(&e)) {
            ConnCtx* ctx = find(cl->h);
            if (ctx == nullptr || ctx->locally_closed) return;
            ctx->locally_closed = true; // report once
            if (cl->abort) shutdown_connection(*ctx, 1);
            if (sink != nullptr) sink->on_backend_closed(cl->h, cl->info);
        } else if (auto* l = std::get_if<EvLingerDone>(&e)) {
            if (ConnCtx* ctx = find(l->h)) finish_linger(*ctx);
        } else if (auto* sd = std::get_if<EvSendStreamDone>(&e)) {
            ConnCtx* ctx = find(sd->h);
            if (ctx == nullptr) return;
            for (std::size_t k = 0; k < ctx->send_streams.size(); ++k) {
                if (ctx->send_streams[k] != sd->stream) continue;
                api_->StreamClose(sd->stream);
                delete ctx->send_ctx[k];
                ctx->send_streams[k] = nullptr;
                ctx->send_ctx[k] = nullptr;
            }
        } else if (auto* r = std::get_if<EvReleased>(&e)) {
            ConnCtx* ctx = find(r->h);
            if (ctx == nullptr) return;
            release(*ctx);
            erase(r->h);
        }
    }

    void open_send_streams(ConnCtx& ctx) {
        ctx.send_streams.assign(reliable_channels_.size(), nullptr);
        ctx.send_ctx.assign(reliable_channels_.size(), nullptr);
        for (std::size_t k = 0; k < reliable_channels_.size(); ++k) {
            auto* sctx = new StreamCtx;
            sctx->conn = &ctx;
            sctx->send_side = true;
            sctx->channel = reliable_channels_[k];
            HQUIC s = nullptr;
            if (QUIC_FAILED(api_->StreamOpen(ctx.conn, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL, stream_cb, sctx, &s))) {
                delete sctx;
                continue;
            }
            const auto prio = settings_.channels[sctx->channel].priority;
            const auto quic_prio = static_cast<std::uint16_t>(0x7FFF + (3 - static_cast<int>(prio)) * 0x1000);
            api_->SetParam(s, QUIC_PARAM_STREAM_PRIORITY, sizeof quic_prio, &quic_prio);
            if (QUIC_FAILED(api_->StreamStart(s, QUIC_STREAM_START_FLAG_IMMEDIATE))) {
                api_->SetCallbackHandler(s, reinterpret_cast<void*>(reject_stream_cb), nullptr);
                api_->StreamClose(s);
                delete sctx;
                continue;
            }
            ctx.send_streams[k] = s;
            ctx.send_ctx[k] = sctx;
        }
    }

    void shutdown_connection(ConnCtx& ctx, std::uint32_t code) {
        if (ctx.shutdown_requested || ctx.released || ctx.conn == nullptr) return;
        ctx.shutdown_requested = true;
        api_->ConnectionShutdown(ctx.conn, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, code);
    }

    void finish_linger(ConnCtx& ctx) {
        if (!ctx.lingering) return;
        ctx.lingering = false;
        shutdown_connection(ctx, ctx.close_code);
    }

    void expire_lingering() {
        const auto now = Clock::now();
        std::vector<ConnCtx*> all;
        {
            std::lock_guard lock(mutex_);
            for (auto& [h, c] : conns_)
                if (c->lingering) all.push_back(c.get());
        }
        for (ConnCtx* c : all)
            if (now >= c->linger_deadline) finish_linger(*c);
    }

    /// Closes every handle of a connection whose shutdown completed (or must be forced).
    void release(ConnCtx& ctx) {
        if (ctx.released) return;
        ctx.released = true;
        for (std::size_t k = 0; k < ctx.send_streams.size(); ++k) {
            if (ctx.send_streams[k] != nullptr) {
                api_->SetCallbackHandler(ctx.send_streams[k], reinterpret_cast<void*>(reject_stream_cb), nullptr);
                api_->StreamClose(ctx.send_streams[k]);
            }
            delete ctx.send_ctx[k];
        }
        ctx.send_streams.clear();
        ctx.send_ctx.clear();
        if (ctx.conn != nullptr) api_->ConnectionClose(ctx.conn);
        ctx.conn = nullptr;
    }

    /// Settings shared by server and client configurations.
    HQUIC open_quic_configuration(bool server) {
        QUIC_SETTINGS s{};
        s.IdleTimeoutMs = static_cast<std::uint64_t>(settings_.timeouts.idle.count());
        s.IsSet.IdleTimeoutMs = TRUE;
        // Server: half-open handshakes live for timeouts.handshake (A-M17); client: the
        // whole connect attempt is bounded by timeouts.connect.
        s.HandshakeIdleTimeoutMs = static_cast<std::uint64_t>(
            (server ? settings_.timeouts.handshake : settings_.timeouts.connect).count());
        s.IsSet.HandshakeIdleTimeoutMs = TRUE;
        s.KeepAliveIntervalMs = static_cast<std::uint32_t>(std::max<std::int64_t>(250, settings_.timeouts.idle.count() / 4));
        s.IsSet.KeepAliveIntervalMs = TRUE;
        s.DisconnectTimeoutMs = static_cast<std::uint32_t>(settings_.timeouts.idle.count());
        s.IsSet.DisconnectTimeoutMs = TRUE;
        s.DatagramReceiveEnabled = TRUE;
        s.IsSet.DatagramReceiveEnabled = TRUE;
        s.PeerUnidiStreamCount = static_cast<std::uint16_t>(reliable_channels_.size());
        s.IsSet.PeerUnidiStreamCount = TRUE;
        s.PeerBidiStreamCount = 0;
        s.IsSet.PeerBidiStreamCount = TRUE;
        // Benchmark-only override (ACK-timer study, docs/BENCHMARK_RESULTS.md). Not
        // settable from the shipped DLL; see src/experiment.hpp.
        if (const auto ack = detail::experiment_overrides().msquic_max_ack_delay_ms; ack != 0) {
            s.MaxAckDelayMs = ack;
            s.IsSet.MaxAckDelayMs = TRUE;
        }
        const QUIC_BUFFER alpn = alpn_buffer();
        HQUIC cfg = nullptr;
        if (QUIC_FAILED(api_->ConfigurationOpen(registration_, &alpn, 1, &s, sizeof s, nullptr, &cfg))) {
            log_.error("ConfigurationOpen failed");
            return nullptr;
        }
        return cfg;
    }

    Status open_server_configuration() {
        const SecurityConfig& sec = settings_.security;
        std::string error;
        if (!sec.certificate_thumbprint.empty()) {
            cert_ = platform::load_from_store(sec.certificate_thumbprint, sec.certificate_store, error);
        } else if (sec.allow_ephemeral_certificate) {
            log_.warning("using an EPHEMERAL self-signed certificate (development only)");
            cert_ = platform::create_ephemeral(2 * 24 * 3600, error);
        } else {
            log_.error("no server certificate configured: set security.certificate_thumbprint "
                       "(or allow_ephemeral_certificate for development)");
            return ErrorCode::CertificateError;
        }
        if (!cert_) {
            log_.error("server certificate: {}", error);
            return ErrorCode::CertificateError;
        }
        const auto info = platform::describe(cert_->get());
        const std::int64_t now = platform::unix_now();
        if (const Status st = certificates::check_validity(info, now); st != ErrorCode::None) {
            log_.error("server certificate {} is {} (valid {} .. {} unix)", info.thumbprint,
                       st == ErrorCode::Expired ? "expired" : "not yet valid", info.not_before, info.not_after);
            cert_.reset();
            return ErrorCode::CertificateError;
        }
        if (!info.has_private_key) {
            log_.error("server certificate {} has no accessible private key", info.thumbprint);
            cert_.reset();
            return ErrorCode::CertificateError;
        }
        const auto warn = std::chrono::duration_cast<std::chrono::seconds>(sec.expiry_warning).count();
        if (info.not_after - now < warn)
            log_.warning("server certificate {} expires in {} hours: rotate it (docs/SECURITY.md)", info.thumbprint,
                         (info.not_after - now) / 3600);
        local_fingerprint_ = info.fingerprint;
        cert_not_after_ = info.not_after;

        server_config_ = open_quic_configuration(true);
        if (server_config_ == nullptr) return ErrorCode::BackendFailure;
        QUIC_CREDENTIAL_CONFIG cred{};
        cred.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_CONTEXT;
        cred.CertificateContext = reinterpret_cast<QUIC_CERTIFICATE*>(const_cast<CERT_CONTEXT*>(cert_->get()));
        cred.Flags = QUIC_CREDENTIAL_FLAG_NONE;
        const QUIC_STATUS st = api_->ConfigurationLoadCredential(server_config_, &cred);
        if (QUIC_FAILED(st)) {
            log_.error("ConfigurationLoadCredential (server) failed: 0x{:08X}", static_cast<std::uint32_t>(st));
            return ErrorCode::CertificateError;
        }
        return ErrorCode::None;
    }

    /// Undoes open_server_configuration() after a failed listen(). No connection can use
    /// the configuration yet (the listener never started), so closing it releases the
    /// credential at once and the certificate can follow.
    void close_server_configuration() {
        if (server_config_ != nullptr) api_->ConfigurationClose(server_config_);
        server_config_ = nullptr;
        cert_.reset();
        local_fingerprint_.reset();
        cert_not_after_ = 0;
    }

    /// Lazily creates the client configuration for a verification mode.
    HQUIC client_configuration(ClientMode mode) {
        HQUIC& cfg = client_configs_[static_cast<int>(mode)];
        if (cfg != nullptr) return cfg;
        cfg = open_quic_configuration(false);
        if (cfg == nullptr) return nullptr;
        QUIC_CREDENTIAL_CONFIG cred{};
        cred.Type = QUIC_CREDENTIAL_TYPE_NONE;
        cred.Flags = QUIC_CREDENTIAL_FLAG_CLIENT;
        switch (mode) {
        case ClientMode::Pinned:
            // Chain validation is replaced by the pin + validity check in
            // verify_pinned_certificate(); the certificate arrives as portable DER.
            cred.Flags |= QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION | QUIC_CREDENTIAL_FLAG_INDICATE_CERTIFICATE_RECEIVED |
                          QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES;
            break;
        case ClientMode::CertificateAuthority:
            break; // Schannel validates chain, name and validity against the Windows trust store
        case ClientMode::Unauthenticated:
            cred.Flags |= QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
            break;
        }
        const QUIC_STATUS st = api_->ConfigurationLoadCredential(cfg, &cred);
        if (QUIC_FAILED(st)) {
            log_.error("ConfigurationLoadCredential (client) failed: 0x{:08X}", static_cast<std::uint32_t>(st));
            api_->ConfigurationClose(cfg);
            cfg = nullptr;
        }
        return cfg;
    }

    /// PEER_CERTIFICATE_RECEIVED (worker thread). Returning a failure status makes
    /// MsQuic abort the handshake with a TLS bad_certificate alert.
    QUIC_STATUS verify_pinned_certificate(ConnCtx& ctx, QUIC_CERTIFICATE* certificate) {
        auto reject = [&](std::string why) {
            ctx.auth_error = std::move(why);
            ctx.auth_failed = true;
            return QUIC_STATUS_BAD_CERTIFICATE;
        };
        if (ctx.pins.empty()) return reject("pinned verification requested without pins");
        const auto* der = reinterpret_cast<const QUIC_BUFFER*>(certificate);
        if (der == nullptr || der->Buffer == nullptr || der->Length == 0) return reject("server presented no certificate");
        const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(der->Buffer), der->Length);
        CertificateFingerprint fp;
        if (!platform::sha256(bytes, fp.sha256)) return reject("cannot hash the server certificate");
        if (std::find(ctx.pins.begin(), ctx.pins.end(), fp) == ctx.pins.end())
            return reject("server certificate " + fp.to_string() + " does not match any pinned fingerprint");
        const auto validity = platform::x509_validity(bytes);
        if (!validity) return reject("cannot parse the server certificate");
        const std::int64_t now = platform::unix_now();
        if (now < validity->not_before) return reject("server certificate is not yet valid");
        if (now > validity->not_after) return reject("server certificate has expired");
        return QUIC_STATUS_SUCCESS;
    }

    /// Long-running servers: the certificate can expire while listening. Clients reject
    /// it from that moment, so warn early and loudly (checked every 10 minutes).
    void check_certificate_expiry() {
        if (cert_not_after_ == 0) return;
        const auto now_mono = Clock::now();
        if (now_mono < next_expiry_check_) return;
        next_expiry_check_ = now_mono + std::chrono::minutes(10);
        const std::int64_t left = cert_not_after_ - platform::unix_now();
        if (left <= 0)
            log_.error("server certificate EXPIRED {} hours ago: clients now reject this server; rotate it "
                       "(docs/SECURITY.md)", -left / 3600);
        else if (left < std::chrono::duration_cast<std::chrono::seconds>(settings_.security.expiry_warning).count())
            log_.warning("server certificate expires in {} hours: rotate it (docs/SECURITY.md)", left / 3600);
    }

    static bool is_certificate_failure(QUIC_STATUS st) {
        const auto u = static_cast<std::uint32_t>(st);
        // TLS alerts: 42-46 bad/unsupported/revoked/expired/unknown certificate,
        // 48 unknown_ca (untrusted chain), 116 certificate_required.
        const std::uint32_t alert = u & 0xFFu;
        const bool tls_cert_alert = (u & 0xFFFFFF00u) == 0x80410100u &&
                                    ((alert >= 42 && alert <= 46) || alert == 48 || alert == 116);
        const bool cert_e = (u & 0xFFFFFF00u) == 0x800B0100u;           // CERT_E_* (chain, expiry, name...)
        const bool sec_e = u == 0x80090325u || u == 0x80090328u ||      // SEC_E_UNTRUSTED_ROOT, SEC_E_CERT_EXPIRED
                           u == 0x80090322u || u == 0x80090327u;        // SEC_E_WRONG_PRINCIPAL, SEC_E_CERT_UNKNOWN
        return tls_cert_alert || cert_e || sec_e;
    }

public:
    std::optional<CertificateFingerprint> local_certificate_fingerprint() const override { return local_fingerprint_; }

private:
    BackendSettings settings_;
    detail::Logger log_;
    const QUIC_API_TABLE* api_ = nullptr;
    HQUIC registration_ = nullptr;
    HQUIC server_config_ = nullptr;
    std::array<HQUIC, 3> client_configs_{};   ///< indexed by ClientMode
    HQUIC listener_ = nullptr;
    std::unique_ptr<platform::CertHandle> cert_;
    std::optional<CertificateFingerprint> local_fingerprint_;
    std::int64_t cert_not_after_ = 0;
    Clock::time_point next_expiry_check_{};
    std::vector<std::uint8_t> reliable_channels_; // ordinal -> channel
    std::vector<int> reliable_ordinal_;           // channel -> ordinal (-1 if unreliable)

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Event> queue_;
    std::unordered_map<BackendHandle, std::unique_ptr<ConnCtx>> conns_;
    BackendHandle next_handle_ = 1;
};

} // namespace

namespace detail {
std::unique_ptr<IBackend> make_msquic_backend() { return std::make_unique<MsQuicBackend>(); }
} // namespace detail

} // namespace msix::net
