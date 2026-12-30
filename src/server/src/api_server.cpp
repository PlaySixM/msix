#include "api_server.hpp"

#include "crypto.hpp"
#include "net_util.hpp"

#include "msix/server/json.hpp"

#include <algorithm>
#include <charconv>
#include <format>

#if !defined(_WIN32)
#include <cerrno>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
using SOCKET = int;
constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SD_BOTH = SHUT_RDWR;
inline int closesocket(SOCKET s) { return ::close(s); }
inline int WSAGetLastError() { return errno; }
constexpr int kSendFlags = MSG_NOSIGNAL; // a closed peer must not raise SIGPIPE
#else
constexpr int kSendFlags = 0;
#endif

namespace msix::server::detail {

namespace {

using steady = std::chrono::steady_clock;
constexpr std::size_t kMaxHeaderBytes = 8 * 1024;
constexpr std::size_t kMaxBodyBytes = 64 * 1024;
constexpr std::size_t kMaxTarget = 512;
constexpr std::size_t kMaxBuckets = 4096;
constexpr std::uintptr_t kInvalid = ~std::uintptr_t{0};

SOCKET sock(std::uintptr_t s) { return static_cast<SOCKET>(s); }

const char* reason_phrase(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default: return status >= 500 ? "Internal Server Error" : "Error";
    }
}

std::string error_body(std::string_view code, std::string_view message) {
    return Json::object({{"api_version", 1},
                         {"ok", false},
                         {"error", Json::object({{"code", code}, {"message", message}})}})
        .dump();
}

void send_all(SOCKET s, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const int n = ::send(s, data.data() + sent, static_cast<int>(std::min<std::size_t>(data.size() - sent, 1 << 20)), kSendFlags);
        if (n <= 0) return;
        sent += static_cast<std::size_t>(n);
    }
}

void respond(SOCKET s, int status, const std::string& body) {
    std::string head = std::format("HTTP/1.1 {} {}\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: {}\r\n"
                                   "Connection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n",
                                   status, reason_phrase(status), body.size());
    if (status == 401) head += "WWW-Authenticate: Bearer\r\n";
    if (status == 429 || status == 503) head += "Retry-After: 60\r\n";
    head += "\r\n";
    send_all(s, head + body);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return std::string(s);
}

std::string address_text(const sockaddr_storage& ss) {
    char buf[64] = {};
    if (ss.ss_family == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in&>(ss).sin_addr, buf, sizeof(buf));
    else if (ss.ss_family == AF_INET6) inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr, buf, sizeof(buf));
    return buf;
}

} // namespace

struct ApiServer::Pending {
    ApiRequest request;
    std::mutex m;
    std::condition_variable cv;
    enum class State { Waiting, Claimed, Done, Abandoned } state = State::Waiting;
    ApiResponse response;
};

ApiServer::ApiServer(Logger& log, AuditLog& audit) : log_(log), audit_(audit) {}

ApiServer::~ApiServer() { stop(); }

Status ApiServer::start(ApiOptions options) {
    if (running_) return {ErrorCode::InvalidState, "the management API is already running"};
    options_ = std::move(options);
    const auto addr = parse_address(options_.bind.address);
    if (!addr) return {ErrorCode::InvalidConfig, "invalid management API address"};
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return {ErrorCode::IoError, "WSAStartup failed"};
    SOCKET s = ::socket(addr->family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return {ErrorCode::IoError, "cannot create the management API socket"};
    }
    BOOL exclusive = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#else
    SOCKET s = ::socket(addr->family, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return {ErrorCode::IoError, "cannot create the management API socket"};
    // Linux: allows a restart while old connections are in TIME_WAIT; it never lets a
    // second socket bind a port that is being listened on.
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
    sockaddr_storage ss{};
    socklen_t len = 0;
    if (addr->family == AF_INET) {
        auto& sin = reinterpret_cast<sockaddr_in&>(ss);
        sin.sin_family = AF_INET;
        sin.sin_addr = addr->v4;
        sin.sin_port = htons(options_.bind.port);
        len = sizeof(sockaddr_in);
    } else {
        auto& sin6 = reinterpret_cast<sockaddr_in6&>(ss);
        sin6.sin6_family = AF_INET6;
        sin6.sin6_addr = addr->v6;
        sin6.sin6_port = htons(options_.bind.port);
        len = sizeof(sockaddr_in6);
    }
    if (::bind(s, reinterpret_cast<sockaddr*>(&ss), len) != 0 || ::listen(s, 16) != 0) {
        const int err = WSAGetLastError();
        closesocket(s);
#if defined(_WIN32)
        WSACleanup();
#endif
        return {ErrorCode::IoError, std::format("cannot listen on {}:{} (error {})", options_.bind.address, options_.bind.port, err)};
    }
    sockaddr_storage bound{};
    socklen_t bound_len = sizeof(bound);
    getsockname(s, reinterpret_cast<sockaddr*>(&bound), &bound_len);
    port_ = ntohs(bound.ss_family == AF_INET ? reinterpret_cast<sockaddr_in&>(bound).sin_port
                                             : reinterpret_cast<sockaddr_in6&>(bound).sin6_port);
    listener_ = static_cast<std::uintptr_t>(s);
    running_ = true;
    acceptor_ = std::thread([this] { accept_loop(); });
    for (std::uint32_t i = 0; i < options_.max_connections; ++i) workers_.emplace_back([this] { worker_loop(); });
    log_.log(LogLevel::Info, "api", "management API listening",
             {{"address", options_.bind.address}, {"port", std::to_string(port_.load())}});
    if (!addr->loopback)
        log_.log(LogLevel::Warning, "api", "management API bound to a non-loopback address without TLS; use a tunnel or a TLS proxy");
    return {};
}

void ApiServer::stop() {
    if (!running_.exchange(false)) return;
    closesocket(sock(listener_));
    {
        // Requests still waiting for the owner thread get 503, before any socket is shut
        // down, so the answer can still reach the client.
        std::lock_guard lock(queue_mutex_);
        for (auto& p : queue_) {
            std::lock_guard pl(p->m);
            if (p->state == Pending::State::Waiting) {
                p->response = {503, error_body("unavailable", "the server is shutting down")};
                p->state = Pending::State::Done;
            }
            p->cv.notify_all();
        }
        queue_.clear();
    }
    {
        std::lock_guard lock(conn_mutex_);
        // Connections still being read are cut; those waiting for an answer finish normally.
        for (const auto& a : active_)
            if (!a.waiting_owner) shutdown(sock(a.socket), SD_BOTH);
        for (const auto& c : connections_) closesocket(sock(c.socket));
        connections_.clear();
    }
    conn_cv_.notify_all();
    if (acceptor_.joinable()) acceptor_.join();
    listener_ = kInvalid;
    for (auto& w : workers_)
        if (w.joinable()) w.join();
    workers_.clear();
    per_key_.clear();
    port_ = 0;
#if defined(_WIN32)
    WSACleanup();
#endif
    log_.log(LogLevel::Info, "api", "management API closed");
}

namespace {

/// Rate-limit key: IPv4 addresses as is; IPv6 addresses by /64, since one host
/// usually controls a whole /64.
std::string rate_key(const sockaddr_storage& ss, bool& loopback) {
    if (ss.ss_family == AF_INET6) {
        const auto& a = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
        static const in6_addr loop = IN6ADDR_LOOPBACK_INIT;
        loopback = memcmp(&a, &loop, sizeof(loop)) == 0;
        if (IN6_IS_ADDR_V4MAPPED(&a)) {
            char buf[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &a.s6_addr[12], buf, sizeof(buf));
            loopback = a.s6_addr[12] == 127;
            return buf;
        }
        if (loopback) return "::1";
        return hex(a.s6_addr, 8) + "::/64";
    }
    const auto& a = reinterpret_cast<const sockaddr_in&>(ss).sin_addr;
    loopback = (ntohl(a.s_addr) >> 24) == 127;
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return buf;
}

} // namespace

void ApiServer::accept_loop() {
    const SOCKET l = sock(listener_); // set before this thread starts; closed by stop()
    while (running_) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(l, &set);
        timeval tv{0, 100'000};
        const int ready = select(static_cast<int>(l) + 1, &set, nullptr, nullptr, &tv);
        if (ready <= 0 || !running_) continue;
        sockaddr_storage ss{};
        socklen_t len = sizeof(ss);
        SOCKET c = ::accept(l, reinterpret_cast<sockaddr*>(&ss), &len);
        if (c == INVALID_SOCKET) continue;
        Conn conn;
        conn.socket = static_cast<std::uintptr_t>(c);
        conn.address = address_text(ss);
        conn.key = rate_key(ss, conn.loopback);
        std::unique_lock lock(conn_mutex_);
        // Remote clients get a share of the connections, so a few slow ones cannot take
        // them all; local tools (loopback) may use every one.
        const std::uint32_t per_key_cap =
            conn.loopback ? options_.max_connections * 2 : std::max<std::uint32_t>(1, options_.max_connections / 2);
        const bool full = connections_.size() + active_.size() >= options_.max_connections * 2 || per_key_[conn.key] >= per_key_cap;
        if (!running_ || full) {
            if (per_key_[conn.key] == 0) per_key_.erase(conn.key);
            lock.unlock();
            if (full) {
                ++rejected_;
                respond(c, 503, error_body("unavailable", "too many connections"));
            }
            closesocket(c);
            continue;
        }
        ++per_key_[conn.key];
        connections_.push_back(std::move(conn));
        lock.unlock();
        conn_cv_.notify_one();
    }
}

void ApiServer::worker_loop() {
    while (true) {
        Conn conn;
        {
            std::unique_lock lock(conn_mutex_);
            conn_cv_.wait(lock, [this] { return !running_ || !connections_.empty(); });
            if (!running_) return;
            conn = std::move(connections_.front());
            connections_.pop_front();
            active_.push_back({conn.socket, false});
        }
        try {
            serve(conn);
        } catch (...) {
            // Never let a malformed request end the thread.
        }
        {
            std::lock_guard lock(conn_mutex_);
            std::erase_if(active_, [&](const Active& a) { return a.socket == conn.socket; });
            if (auto it = per_key_.find(conn.key); it != per_key_.end() && --it->second == 0) per_key_.erase(it);
        }
        closesocket(sock(conn.socket));
    }
}

void ApiServer::set_waiting(std::uintptr_t socket) {
    std::lock_guard lock(conn_mutex_);
    for (auto& a : active_)
        if (a.socket == socket) a.waiting_owner = true;
}

bool ApiServer::allow(const std::string& key, bool auth_failure) {
    std::lock_guard lock(rate_mutex_);
    const auto now = steady::now();
    if (buckets_.size() > kMaxBuckets) {
        // Forget idle clients first, then the least recently seen quarter. Never all at
        // once: that would reset everyone's failure budget.
        std::erase_if(buckets_, [&](const auto& kv) { return now - kv.second.refill > std::chrono::minutes(2); });
        if (buckets_.size() > kMaxBuckets) {
            std::vector<std::pair<steady::time_point, std::string>> by_age;
            by_age.reserve(buckets_.size());
            for (const auto& [k, b] : buckets_) by_age.emplace_back(b.refill, k);
            std::nth_element(by_age.begin(), by_age.begin() + static_cast<std::ptrdiff_t>(by_age.size() / 4), by_age.end());
            for (std::size_t i = 0; i < by_age.size() / 4; ++i) buckets_.erase(by_age[i].second);
        }
    }
    const double rate = options_.requests_per_minute / 60.0;
    const double fail_rate = options_.auth_failures_per_minute / 60.0;
    auto [it, fresh] = buckets_.try_emplace(key);
    Bucket& b = it->second;
    if (fresh) {
        b.tokens = options_.requests_per_minute;
        b.failures = options_.auth_failures_per_minute;
        b.refill = now;
    }
    const double elapsed = std::chrono::duration<double>(now - b.refill).count();
    b.tokens = std::min<double>(options_.requests_per_minute, b.tokens + elapsed * rate);
    b.failures = std::min<double>(options_.auth_failures_per_minute, b.failures + elapsed * fail_rate);
    b.refill = now;
    if (auth_failure) {
        b.failures = std::max(0.0, b.failures - 1.0);
        return b.failures >= 1.0;
    }
    if (b.failures < 1.0 || b.tokens < 1.0) return false;
    b.tokens -= 1.0;
    return true;
}

bool ApiServer::audit_due(const std::string& key, std::uint32_t& suppressed) {
    std::lock_guard lock(rate_mutex_);
    const auto now = steady::now();
    auto [it, fresh] = buckets_.try_emplace(key);
    Bucket& b = it->second;
    if (fresh) {
        b.tokens = options_.requests_per_minute;
        b.failures = options_.auth_failures_per_minute;
        b.refill = now;
    }
    if (b.last_audit != steady::time_point{} && now - b.last_audit < std::chrono::seconds(10)) {
        ++b.suppressed;
        return false;
    }
    suppressed = b.suppressed;
    b.suppressed = 0;
    b.last_audit = now;
    return true;
}

void ApiServer::serve(const Conn& conn) {
    const SOCKET s = sock(conn.socket);
    const std::string& address = conn.address;
    // The head must arrive quickly (a client holding connections open without sending
    // gets little time); the whole request, including the answer, within the timeout.
    const auto head_timeout = std::min(options_.timeout, std::chrono::milliseconds(2000));
#if defined(_WIN32)
    const DWORD rcv = static_cast<DWORD>(head_timeout.count());
    const DWORD snd = static_cast<DWORD>(options_.timeout.count());
#else
    const auto tv_of = [](std::chrono::milliseconds ms) {
        return timeval{static_cast<time_t>(ms.count() / 1000), static_cast<suseconds_t>((ms.count() % 1000) * 1000)};
    };
    const timeval rcv = tv_of(head_timeout);
    const timeval snd = tv_of(options_.timeout);
#endif
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd), sizeof(snd));
    const auto start = steady::now();
    const auto head_deadline = start + head_timeout;
    const auto deadline = start + options_.timeout;
    auto reject = [&](int status, std::string_view code, std::string_view message) {
        ++rejected_;
        respond(s, status, error_body(code, message));
    };

    // ---- read the head ----------------------------------------------------------------------
    std::string data;
    std::size_t head_end = std::string::npos;
    char buf[4096];
    while (head_end == std::string::npos) {
        if (steady::now() > head_deadline) return reject(408, "timeout", "request not received in time");
        const int n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (!data.empty() || steady::now() >= head_deadline) ++rejected_; // a slow or truncated request
            return; // closed or timed out: nothing to answer
        }
        data.append(buf, static_cast<std::size_t>(n));
        head_end = data.find("\r\n\r\n");
        if (head_end == std::string::npos && data.size() > kMaxHeaderBytes) return reject(431, "invalid-argument", "request head too large");
    }
    if (head_end > kMaxHeaderBytes) return reject(431, "invalid-argument", "request head too large");
    ++requests_;
    const std::string_view head(data.data(), head_end);

    // ---- request line -----------------------------------------------------------------------
    const auto line_end = head.find("\r\n");
    const std::string_view request_line = head.substr(0, line_end);
    const auto sp1 = request_line.find(' ');
    const auto sp2 = request_line.find(' ', sp1 == std::string_view::npos ? sp1 : sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) return reject(400, "invalid-argument", "malformed request line");
    const std::string method(request_line.substr(0, sp1));
    const std::string target(request_line.substr(sp1 + 1, sp2 - sp1 - 1));
    const std::string_view version = request_line.substr(sp2 + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0") return reject(400, "invalid-argument", "unsupported HTTP version");
    if (method != "GET" && method != "POST") return reject(405, "invalid-argument", "only GET and POST are supported");
    if (target.empty() || target.front() != '/' || target.size() > kMaxTarget)
        return reject(400, "invalid-argument", "invalid request target");
    for (char c : target)
        if (static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) >= 0x7F)
            return reject(400, "invalid-argument", "invalid character in the request target");

    // ---- headers ----------------------------------------------------------------------------
    std::string authorization, content_length_text;
    bool has_authorization = false, has_length = false;
    std::size_t count = 0;
    for (std::size_t pos = line_end == std::string_view::npos ? head.size() : line_end + 2; pos < head.size();) {
        auto end = head.find("\r\n", pos);
        if (end == std::string_view::npos) end = head.size();
        const std::string_view h = head.substr(pos, end - pos);
        pos = end + 2;
        if (++count > 64) return reject(431, "invalid-argument", "too many headers");
        if (h.empty() || h.front() == ' ' || h.front() == '\t') return reject(400, "invalid-argument", "malformed header");
        const auto colon = h.find(':');
        if (colon == std::string_view::npos || colon == 0) return reject(400, "invalid-argument", "malformed header");
        // Header names are tokens (RFC 9110): no spaces before the colon, which would let
        // "Transfer-Encoding : chunked" slip past the check below.
        for (char c : h.substr(0, colon)) {
            const bool tchar = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                               std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
            if (!tchar) return reject(400, "invalid-argument", "invalid header name");
        }
        const std::string name = lower(h.substr(0, colon));
        const std::string value = trim(h.substr(colon + 1));
        for (char c : value)
            if (static_cast<unsigned char>(c) < 0x20 && c != '\t') return reject(400, "invalid-argument", "control character in a header");
        if (name == "transfer-encoding") return reject(501, "invalid-argument", "chunked or encoded bodies are not supported");
        if (name == "content-length") {
            if (has_length) return reject(400, "invalid-argument", "duplicate Content-Length");
            has_length = true;
            content_length_text = value;
        } else if (name == "authorization") {
            if (has_authorization) return reject(400, "invalid-argument", "duplicate Authorization");
            has_authorization = true;
            authorization = value;
        }
    }
    std::size_t content_length = 0;
    if (has_length) {
        const auto [p, ec] = std::from_chars(content_length_text.data(), content_length_text.data() + content_length_text.size(), content_length);
        if (ec != std::errc{} || p != content_length_text.data() + content_length_text.size())
            return reject(400, "invalid-argument", "invalid Content-Length");
        if (content_length > kMaxBodyBytes) return reject(413, "limit-exceeded", "body larger than 64 KiB");
    }
    if (method == "POST" && !has_length) return reject(400, "invalid-argument", "POST requires Content-Length");

    // ---- rate limit and authentication (before reading the body) ----------------------------
    const auto deny_audit = [&](std::string detail) {
        // Throttled per client: rejected requests must not be able to flood the audit
        // trail (and push real administrative actions out of it).
        std::uint32_t suppressed = 0;
        if (!audit_due(conn.key, suppressed)) return;
        if (suppressed != 0) detail += " (" + std::to_string(suppressed) + " more rejected since the last entry)";
        log_.log(LogLevel::Warning, "api", "request rejected", {{"address", address}, {"reason", detail}});
        AuditEntry e;
        e.time = std::chrono::system_clock::now();
        e.actor = "anonymous";
        e.source = "api";
        e.action = "api " + method + " " + target.substr(0, target.find('?'));
        e.target = address;
        e.outcome = "denied";
        e.detail = std::move(detail);
        audit_.record(std::move(e));
    };
    if (!allow(conn.key, false)) {
        deny_audit("rate limited");
        return reject(429, "limit-exceeded", "too many requests or failed authentications; retry later");
    }
    std::string identity;
    {
        std::string token;
        if (authorization.size() > 7 && lower(authorization.substr(0, 7)) == "bearer ") token = trim(authorization.substr(7));
        bool matched = false;
        std::string matched_name;
        if (!token.empty() && token.size() <= 128) {
            const std::string hash = sha256_hex(token);
            for (const auto& k : options_.keys) {
                const bool eq = constant_time_equal(hash, k.sha256); // compare every key: no early exit
                if (eq && !matched) {
                    matched = true;
                    matched_name = k.name;
                }
            }
        }
        if (!matched) {
            const bool still_allowed = allow(conn.key, true);
            deny_audit(has_authorization ? "invalid API key" : "no API key");
            if (!still_allowed) return reject(429, "limit-exceeded", "too many failed authentications; retry later");
            return reject(401, "unauthenticated", "a valid API key is required (Authorization: Bearer <token>)");
        }
        identity = "api:" + matched_name;
    }

    // ---- body -------------------------------------------------------------------------------
    std::string body = data.substr(head_end + 4);
    while (body.size() < content_length) {
        if (steady::now() > deadline) return reject(408, "timeout", "body not received in time");
        const int n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) return;
        body.append(buf, static_cast<std::size_t>(n));
    }
    if (body.size() > content_length) body.resize(content_length);

    // ---- hand over to the owner thread --------------------------------------------------------
    auto p = std::make_shared<Pending>();
    p->request.method = method;
    const auto q = target.find('?');
    p->request.path = target.substr(0, q);
    p->request.query = q == std::string::npos ? "" : target.substr(q + 1);
    p->request.body = std::move(body);
    p->request.identity = identity;
    p->request.address = address;
    set_waiting(conn.socket); // from here on, stop() answers it instead of cutting it
    {
        std::lock_guard lock(queue_mutex_);
        if (!running_) return reject(503, "unavailable", "the server is shutting down");
        queue_.push_back(p);
    }
    std::unique_lock lock(p->m);
    p->cv.wait_until(lock, deadline, [&] { return p->state != Pending::State::Waiting; });
    if (p->state == Pending::State::Waiting) {
        // Not started: abandon it, so it never runs after the client was told it failed.
        p->state = Pending::State::Abandoned;
        lock.unlock();
        return reject(503, "unavailable", "the server did not answer in time (is update() being called?)");
    }
    // Claimed: the owner thread is running it; wait for the result however long it takes.
    p->cv.wait(lock, [&] { return p->state == Pending::State::Done; });
    const ApiResponse r = p->response;
    lock.unlock();
    if (r.status >= 400) ++rejected_;
    respond(s, r.status, r.body);
}

void ApiServer::process(const std::function<ApiResponse(const ApiRequest&)>& handler) {
    std::deque<std::shared_ptr<Pending>> batch;
    {
        std::lock_guard lock(queue_mutex_);
        batch.swap(queue_);
    }
    for (auto& p : batch) {
        {
            std::lock_guard lock(p->m);
            if (p->state != Pending::State::Waiting) continue;
            p->state = Pending::State::Claimed;
        }
        ApiResponse r;
        try {
            r = handler(p->request);
        } catch (const std::exception& e) {
            log_.log(LogLevel::Error, "api", "request handler failed", {{"error", e.what()}, {"path", p->request.path}});
            r = {500, error_body("internal", "internal error (see the server log)")};
        } catch (...) {
            r = {500, error_body("internal", "internal error (see the server log)")};
        }
        {
            std::lock_guard lock(p->m);
            p->response = std::move(r);
            p->state = Pending::State::Done;
        }
        p->cv.notify_all();
    }
}

} // namespace msix::server::detail
