// ServerManager. See docs/SERVER_MANAGEMENT_ARCHITECTURE.md.
#include "msix/server/server.hpp"

#include "api_server.hpp"
#include "crypto.hpp"
#include "net_util.hpp"
#include "state_store.hpp"

#include <algorithm>
#include <deque>
#include <format>
#include <map>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <fstream>
#include <thread>
#include <sys/resource.h>
#include <unistd.h>
namespace { inline unsigned long GetCurrentProcessId() { return static_cast<unsigned long>(::getpid()); } }
#endif

namespace msix::server {

namespace fs = std::filesystem;
using steady = std::chrono::steady_clock;
using sys_clock = std::chrono::system_clock;

namespace {

constexpr std::size_t kMaxErrorEvents = 20;
constexpr std::size_t kMaxPasswordFailures = 5;          // per address (or identity) per minute
constexpr std::size_t kMaxGlobalPasswordFailures = 50;   // all addresses together per minute
constexpr std::size_t kMaxPasswordFailureKeys = 4096;

std::string quote_arg(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::string truncate(std::string_view s, std::size_t n) {
    return s.size() <= n ? std::string(s) : std::string(s.substr(0, n)) + "...";
}

std::string iso(sys_clock::time_point t) {
    return std::format("{:%Y-%m-%dT%H:%M:%S}Z", std::chrono::time_point_cast<std::chrono::seconds>(t));
}

int http_status(ErrorCode c) {
    switch (c) {
    case ErrorCode::None: return 200;
    case ErrorCode::InvalidArgument: return 400;
    case ErrorCode::InvalidConfig: return 400;
    case ErrorCode::Unauthenticated: return 401;
    case ErrorCode::PermissionDenied: return 403;
    case ErrorCode::NotFound: return 404;
    case ErrorCode::AlreadyExists: return 409;
    case ErrorCode::InvalidState: return 409;
    case ErrorCode::LimitExceeded: return 429;
    case ErrorCode::Unavailable: return 503;
    default: return 500;
    }
}

std::string api_ok(Json data) { return Json::object({{"api_version", 1}, {"ok", true}, {"data", std::move(data)}}).dump(); }
std::string api_error(ErrorCode code, std::string_view message) {
    return Json::object({{"api_version", 1},
                         {"ok", false},
                         {"error", Json::object({{"code", to_string(code)}, {"message", message}})}})
        .dump();
}

Json to_json(const SessionInfo& s) {
    return Json::object({{"session_id", s.session_id}, {"identity", s.identity}, {"name", s.name}, {"address", s.address},
                         {"connected_at", iso(s.connected_at)}, {"ping_ms", s.ping_ms}});
}

Json to_json(const ResourceStatus& r) {
    return Json::object({{"id", r.id}, {"state", r.state}, {"version", r.version}, {"last_error", r.last_error},
                         {"memory_bytes", r.memory_bytes}});
}

} // namespace

Json to_json(const MonitorSnapshot& s) {
    Json resources = Json::array();
    for (const auto& r : s.resources) resources.push(to_json(r));
    Json errors = Json::array();
    for (const auto& e : s.recent_errors)
        errors.push(Json::object({{"time", iso(e.time)}, {"source", e.source}, {"message", e.message}}));
    Json reasons = Json::array();
    for (const auto& r : s.health_reasons) reasons.push(r);
    Json j = Json::object({
        {"time", iso(s.time)},
        {"server", Json::object({{"id", s.server_id}, {"name", s.server_name}, {"environment", s.environment},
                                 {"state", to_string(s.state)}, {"uptime_s", s.uptime.count()},
                                 {"process_uptime_s", s.process_uptime.count()}, {"maintenance", s.maintenance},
                                 {"recovered_from_unclean_shutdown", s.recovered_from_unclean_shutdown},
                                 {"restart_in_s", s.restart_in ? Json(s.restart_in->count()) : Json()}})},
        {"sessions", Json::object({{"connected", s.sessions}, {"capacity", s.max_players}, {"joins_allowed", s.joins_allowed},
                                   {"joins_denied", s.joins_denied}})},
        {"resources", Json::object({{"list", resources}, {"failed", s.resources_failed}})},
        {"process", Json::object({{"cpu_percent", s.cpu_percent}, {"working_set_bytes", s.working_set_bytes},
                                  {"private_bytes", s.private_bytes}, {"threads", s.threads}})},
        {"administration", Json::object({{"commands_executed", s.commands_executed}, {"commands_denied", s.commands_denied},
                                         {"api_requests", s.api_requests}, {"api_rejected", s.api_rejected}})},
        {"errors", Json::object({{"total", s.errors_total}, {"last_minute", s.errors_last_minute}, {"recent", errors}})},
        {"health", Json::object({{"status", to_string(s.health)}, {"reasons", reasons}})},
    });
    if (s.network) {
        const auto& n = *s.network;
        j.set("network", Json::object({{"active_connections", n.active_connections}, {"pending_connections", n.pending_connections},
                                       {"accepted_total", n.accepted_total}, {"rejected_total", n.rejected_total},
                                       {"timeouts_total", n.timeouts_total}, {"rate_limited_total", n.rate_limited_total},
                                       {"bytes_sent", n.bytes_sent}, {"bytes_received", n.bytes_received},
                                       {"messages_sent", n.messages_sent}, {"messages_received", n.messages_received}}));
    } else {
        j.set("network", Json());
    }
    return j;
}

struct ServerManager::Impl {
    struct Registered {
        CommandSpec spec;
        CommandHandler handler;
    };

    ServerOptions opt;
    ServerConfig& cfg = opt.config;
    Logger log;
    AuditLog audit;
    AccessControl access;
    detail::ApiServer api{log, audit};
    ServerState state = ServerState::Stopped;
    std::vector<std::shared_ptr<IServerComponent>> components;
    std::size_t started_components = 0;
    std::map<std::string, Registered, std::less<>> commands;

    // Policy and persisted state
    std::vector<Ban> bans;
    std::vector<AllowlistEntry> allowlist;
    bool maintenance = false;
    std::string maintenance_message;
    bool state_loaded = false;
    std::string state_error;              // why state.toml could not be loaded
    fs::path state_file, marker_file;
    std::unordered_map<std::string, std::deque<steady::time_point>> password_failures;
    std::deque<steady::time_point> global_password_failures;

    // Configuration changes that apply at the next start (reload_config).
    std::optional<ServerConfig> pending;
    // Management API: requests run inside api.process(); closing or reopening the API from
    // there would join the worker that waits for the running request, so it is deferred.
    bool in_api_process = false;
    bool api_close_deferred = false;
    bool api_reopen_deferred = false;
    std::string api_signature;            // options the running API was opened with
    std::string good_password_digest;

    // Restart schedule
    std::optional<steady::time_point> restart_at;
    std::string restart_reason;
    std::size_t next_warning = 0;
    std::function<void(const std::string&)> restart_handler;

    // Monitoring
    steady::time_point created_at, running_since;
    bool recovered = false;
    std::uint64_t joins_allowed = 0, joins_denied = 0, commands_executed = 0, commands_denied = 0, errors_total = 0;
    std::deque<ErrorEvent> errors;
    std::deque<steady::time_point> error_times;
    steady::time_point cpu_sample_at{};
    std::uint64_t cpu_sample_100ns = 0;
    double cpu_percent = 0.0;

    explicit Impl(ServerOptions o) : opt(std::move(o)) {
        if (!opt.clock) opt.clock = [] { return steady::now(); };
        if (!opt.wall_clock) opt.wall_clock = [] { return sys_clock::now(); };
        created_at = now();
        maintenance = cfg.maintenance;
        maintenance_message = cfg.maintenance_message;
        state_file = cfg.state_directory / "state.toml";
        marker_file = cfg.state_directory / "server.running";
    }

    steady::time_point now() const { return opt.clock(); }
    sys_clock::time_point wall() const { return opt.wall_clock(); }

    // ---- audit and errors ----------------------------------------------------------------------

    void record(const Invoker& by, std::string action, std::string target, std::string outcome, std::string detail) {
        AuditEntry e;
        e.time = wall();
        e.actor = by.identity;
        e.source = to_string(by.source);
        e.action = std::move(action);
        e.target = std::move(target);
        e.outcome = std::move(outcome);
        e.detail = log.redact(truncate(detail, 512));
        audit.record(std::move(e));
    }

    void error_event(std::string_view source, std::string_view message) {
        ++errors_total;
        const std::string text = log.redact(truncate(message, 512));
        errors.push_back({wall(), std::string(source), text});
        while (errors.size() > kMaxErrorEvents) errors.pop_front();
        error_times.push_back(now());
        while (error_times.size() > 10'000) error_times.pop_front();
        log.log(LogLevel::Error, "server", text, {{"source", std::string(source)}});
    }

    // ---- persistence ---------------------------------------------------------------------------

    /// Mutations of persisted state are refused while state.toml could not be loaded: a
    /// save would replace the file with an incomplete state and lose every ban in it.
    Status ensure_state() const {
        if (state_loaded) return {};
        return {ErrorCode::InvalidState, "the persisted state could not be loaded (" + state_error +
                                             "); fix or remove state.toml, then start the server"};
    }

    void save() {
        if (!state_loaded || state_file.empty()) return;
        detail::PersistedState s;
        s.bans = bans;
        s.allowlist = allowlist;
        s.roles = access.runtime_assignments();
        if (Status st = detail::save_state(state_file, s); !st) error_event("state", "cannot save the server state: " + st.message());
    }

    /// Loads state.toml (at creation, and again at start until it succeeds).
    void try_load() {
        if (state_loaded) return;
        if (Status st = load(); st) {
            state_loaded = true;
            state_error.clear();
        } else {
            state_error = st.message();
        }
    }

    Status load() {
        std::vector<std::string> warnings;
        auto s = detail::load_state(state_file, &warnings);
        if (!s) return s.error();
        for (const auto& w : warnings) log.log(LogLevel::Warning, "state", w);
        bans = std::move(s.value().bans);
        allowlist = std::move(s.value().allowlist);
        for (const auto& [id, roles] : s.value().roles)
            for (const auto& r : roles)
                if (Status st = access.assign(id, r); !st && st.code() != ErrorCode::AlreadyExists)
                    log.log(LogLevel::Warning, "state", "skipped persisted role", {{"identity", id}, {"role", r}, {"error", st.message()}});
        return {};
    }

    void purge_expired_bans() {
        const auto t = wall();
        const auto before = bans.size();
        std::erase_if(bans, [&](const Ban& b) { return b.expires && *b.expires <= t; });
        if (bans.size() != before) save();
    }

    // ---- lifecycle -------------------------------------------------------------------------

    void set_state(ServerState s, std::string_view reason = {}) {
        if (state == s) return;
        const ServerState from = state;
        state = s;
        log.log(s == ServerState::Failed ? LogLevel::Error : LogLevel::Info, "server",
                std::format("{} -> {}", to_string(from), to_string(s)), reason.empty() ? std::vector<LogField>{} : std::vector<LogField>{{"reason", std::string(reason)}});
    }

    void stop_components(steady::time_point deadline) {
        while (started_components > 0) {
            auto& c = components[--started_components];
            const auto left = std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now()), std::chrono::milliseconds(0));
            try {
                c->stop(left);
            } catch (...) {
                error_event("component:" + c->name(), "stop() threw an exception");
            }
            log.log(LogLevel::Info, "server", "component stopped", {{"component", c->name()}});
        }
    }

    Status start() {
        if (state != ServerState::Stopped && state != ServerState::Failed)
            return {ErrorCode::InvalidState, std::string("cannot start while ") + to_string(state)};
        set_state(ServerState::Starting);
        if (pending) apply_pending();
        std::error_code ec;
        fs::create_directories(cfg.state_directory, ec);
        auto fail = [&](Status st) {
            stop_components(now() + cfg.grace);
            set_state(ServerState::Failed, st.message());
            error_event("server", "start failed: " + st.message());
            return st;
        };
        try_load();
        if (Status st = ensure_state(); !st) return fail(st);
        // A run marker left behind means the previous run did not stop cleanly.
        if (fs::exists(marker_file, ec)) {
            recovered = true;
            log.log(LogLevel::Warning, "server", "the previous run did not stop cleanly; persisted state was reloaded");
            record({std::string(kConsoleIdentity), InvocationSource::Internal, {}}, "server recovery", {}, "ok",
                   "unclean shutdown detected");
        }
        if (Status st = detail::write_file_atomic(marker_file, std::format("pid {}\nstarted {}\n", GetCurrentProcessId(), iso(wall())));
            !st)
            return fail(st);
        // The API stays open across restart() unless its settings changed (a revoked key
        // must stop working when the restart applies the new configuration).
        if (api.running() && api_signature != api_wanted()) {
            if (in_api_process) api_reopen_deferred = true;
            else api.stop();
        }
        if (!api.running() && !api_reopen_deferred) {
            if (Status st = open_api(); !st) {
                fs::remove(marker_file, ec);
                return fail(st);
            }
        }
        for (started_components = 0; started_components < components.size();) {
            auto& c = components[started_components];
            Status st;
            try {
                st = c->start();
            } catch (const std::exception& e) {
                st = {ErrorCode::Internal, std::string("start() threw: ") + e.what()};
            } catch (...) {
                st = {ErrorCode::Internal, "start() threw an exception"};
            }
            if (!st) {
                fs::remove(marker_file, ec);
                return fail({st.code(), "component '" + c->name() + "' failed to start: " + st.message()});
            }
            ++started_components;
            log.log(LogLevel::Info, "server", "component started", {{"component", c->name()}});
        }
        if (cfg.autostart_resources && opt.resources != nullptr) {
            if (Status st = opt.resources->start_all(); !st) error_event("resources", "some resources failed to start: " + st.message());
        }
        running_since = now();
        set_state(ServerState::Running);
        return {};
    }

    /// The API options as a comparable text ("" when the API is disabled).
    std::string api_wanted() const {
        if (!cfg.api_enabled) return {};
        std::string s = std::format("{}|{}|{}|{}|{}|{}|{}", cfg.api.address, cfg.api.port, cfg.api_max_connections,
                                    cfg.api_request_timeout.count(), cfg.api_requests_per_minute, cfg.api_auth_failures_per_minute,
                                    cfg.api_allow_remote);
        for (const auto& k : cfg.api_keys) s += "|" + k.name + ":" + k.sha256;
        return s;
    }

    Status open_api() {
        if (!cfg.api_enabled) return {};
        detail::ApiOptions o;
        o.bind = cfg.api;
        o.max_connections = cfg.api_max_connections;
        o.timeout = cfg.api_request_timeout;
        o.requests_per_minute = cfg.api_requests_per_minute;
        o.auth_failures_per_minute = cfg.api_auth_failures_per_minute;
        o.keys = cfg.api_keys;
        if (Status st = api.start(std::move(o)); !st) return st;
        api_signature = api_wanted();
        return {};
    }

    void close_api() {
        if (in_api_process) api_close_deferred = true;
        else api.stop();
    }

    /// Runs the API work that could not be done inside api.process().
    void after_api_process() {
        if (api_close_deferred) {
            api_close_deferred = false;
            api_reopen_deferred = false;
            api.stop();
            return;
        }
        if (api_reopen_deferred) {
            api_reopen_deferred = false;
            api.stop();
            if (state == ServerState::Running || state == ServerState::Starting)
                if (Status st = open_api(); !st) error_event("api", "cannot reopen the management API: " + st.message());
        }
    }

    /// Applies a configuration reloaded earlier whose changes needed a restart.
    void apply_pending() {
        ServerConfig n = std::move(*pending);
        pending.reset();
        // These need a new ServerManager (files already open, state already loaded there).
        n.state_directory = cfg.state_directory;
        n.log_directory = cfg.log_directory;
        n.log_rotation = cfg.log_rotation;
        n.base_directory = cfg.base_directory;
        AccessControl fresh;
        for (const auto& role : n.roles)
            if (Status st = fresh.define_role(role); !st) log.log(LogLevel::Error, "config", "role not applied: " + st.message());
        for (const auto& [id, roles] : n.assignments)
            for (const auto& r : roles) (void)fresh.assign(id, r, true);
        for (const auto& [id, roles] : access.runtime_assignments())
            for (const auto& r : roles)
                if (Status st = fresh.assign(id, r); !st && st.code() != ErrorCode::AlreadyExists)
                    log.log(LogLevel::Warning, "config", "runtime role dropped", {{"identity", id}, {"role", r}, {"error", st.message()}});
        access = std::move(fresh);
        cfg = std::move(n);
        if (!cfg.password_hash.empty()) log.add_secret(cfg.password_hash);
        log.log(LogLevel::Info, "config", "configuration changes that needed a restart are now applied");
        save(); // runtime roles whose role no longer exists are gone
    }

    Status stop(std::string_view reason, bool keep_api, std::chrono::seconds grace) {
        if (state != ServerState::Running) {
            if (!keep_api) close_api();
            if (state == ServerState::Failed || state == ServerState::Stopped) return {};
            return {ErrorCode::InvalidState, std::string("cannot stop while ") + to_string(state)};
        }
        set_state(ServerState::Stopping, reason);
        restart_at.reset();
        const auto deadline = now() + grace;
        if (opt.sessions != nullptr) {
            try {
                (void)opt.sessions->send_message("", "Server: " + std::string(reason));
                for (const auto& s : opt.sessions->sessions()) (void)opt.sessions->disconnect(s.session_id, reason);
            } catch (...) {
                error_event("sessions", "the session provider threw during shutdown");
            }
        }
        if (opt.resources != nullptr) {
            try {
                opt.resources->stop_all();
            } catch (...) {
                error_event("resources", "the resource controller threw during shutdown");
            }
        }
        stop_components(deadline);
        save();
        std::error_code ec;
        fs::remove(marker_file, ec);
        if (!keep_api) close_api();
        set_state(ServerState::Stopped, reason);
        log.flush();
        return {};
    }

    void announce(std::string_view text) {
        log.log(LogLevel::Info, "server", "announcement", {{"text", std::string(text)}});
        if (opt.sessions != nullptr) (void)opt.sessions->send_message("", text);
    }

    void tick_restart() {
        if (!restart_at) return;
        const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(*restart_at - now());
        while (next_warning < cfg.restart_warnings.size() && remaining <= cfg.restart_warnings[next_warning]) {
            announce("Server restart in " + format_duration(cfg.restart_warnings[next_warning]) +
                     (restart_reason.empty() ? "" : ": " + restart_reason));
            ++next_warning;
        }
        if (*restart_at <= now()) {
            const std::string reason = restart_reason.empty() ? "scheduled restart" : restart_reason;
            restart_at.reset();
            record({std::string(kConsoleIdentity), InvocationSource::Internal, {}}, "scheduled restart", {}, "ok", reason);
            if (restart_handler) restart_handler(reason);
            else (void)restart(reason);
        }
    }

    Status restart(std::string_view reason) {
        if (state != ServerState::Running) return {ErrorCode::InvalidState, "the server is not running"};
        if (Status st = stop(reason, true, cfg.grace); !st) return st;
        return start();
    }

    // ---- monitoring ------------------------------------------------------------------------

#if !defined(_WIN32)
    void sample_cpu() {
        rusage ru{};
        if (getrusage(RUSAGE_SELF, &ru) != 0) return;
        const auto us = [](timeval t) { return static_cast<std::uint64_t>(t.tv_sec) * 1'000'000u + static_cast<std::uint64_t>(t.tv_usec); };
        const std::uint64_t total = (us(ru.ru_utime) + us(ru.ru_stime)) * 10; // in 100 ns units, as on Windows
        const auto t = steady::now();
        if (cpu_sample_at != steady::time_point{}) {
            const double wall_100ns = std::chrono::duration<double>(t - cpu_sample_at).count() * 1e7;
            const double cores = std::max(1u, std::thread::hardware_concurrency());
            if (wall_100ns > 0) cpu_percent = std::clamp(100.0 * static_cast<double>(total - cpu_sample_100ns) / (wall_100ns * cores), 0.0, 100.0);
        }
        cpu_sample_at = t;
        cpu_sample_100ns = total;
    }

    /// Resident set, private memory (RssAnon) and thread count from /proc/self/status.
    static void process_memory(MonitorSnapshot& s) {
        std::ifstream in("/proc/self/status");
        std::string key;
        while (in >> key) {
            std::uint64_t v = 0;
            if (key == "VmRSS:" && in >> v) s.working_set_bytes = v * 1024;
            else if (key == "RssAnon:" && in >> v) s.private_bytes = v * 1024;
            else if (key == "Threads:" && in >> v) s.threads = static_cast<std::uint32_t>(v);
            std::string rest;
            std::getline(in, rest);
        }
    }
#else
    void sample_cpu() {
        FILETIME create, exit, kernel, user;
        if (!GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user)) return;
        const auto to64 = [](FILETIME f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        const std::uint64_t total = to64(kernel) + to64(user);
        const auto t = steady::now();
        if (cpu_sample_at != steady::time_point{}) {
            const double wall_100ns = std::chrono::duration<double>(t - cpu_sample_at).count() * 1e7;
            const DWORD cores = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
            if (wall_100ns > 0) cpu_percent = std::clamp(100.0 * static_cast<double>(total - cpu_sample_100ns) / (wall_100ns * cores), 0.0, 100.0);
        }
        cpu_sample_at = t;
        cpu_sample_100ns = total;
    }
#endif

    MonitorSnapshot snapshot() {
        MonitorSnapshot s;
        s.time = wall();
        s.server_id = cfg.id;
        s.server_name = cfg.name;
        s.environment = cfg.environment;
        s.state = state;
        s.uptime = state == ServerState::Running ? std::chrono::duration_cast<std::chrono::seconds>(now() - running_since) : std::chrono::seconds(0);
        s.process_uptime = std::chrono::duration_cast<std::chrono::seconds>(now() - created_at);
        s.maintenance = maintenance;
        s.recovered_from_unclean_shutdown = recovered;
        if (restart_at) s.restart_in = std::max(std::chrono::seconds(0), std::chrono::duration_cast<std::chrono::seconds>(*restart_at - now()));
        s.max_players = cfg.max_players;
        s.joins_allowed = joins_allowed;
        s.joins_denied = joins_denied;
        if (opt.sessions != nullptr) s.sessions = static_cast<std::uint32_t>(opt.sessions->sessions().size());
        if (opt.resources != nullptr) {
            s.resources = opt.resources->resources();
            for (const auto& r : s.resources)
                if (r.state == "failed") ++s.resources_failed;
        }
        if (cpu_sample_at == steady::time_point{} || steady::now() - cpu_sample_at > std::chrono::seconds(1)) sample_cpu();
        s.cpu_percent = cpu_percent;
#if !defined(_WIN32)
        process_memory(s);
#else
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            s.working_set_bytes = pmc.WorkingSetSize;
            s.private_bytes = pmc.PrivateUsage;
        }
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            const DWORD pid = GetCurrentProcessId();
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                if (te.th32OwnerProcessID == pid) ++s.threads;
            CloseHandle(snap);
        }
#endif
        if (opt.network != nullptr) s.network = opt.network->network_stats();
        s.commands_executed = commands_executed;
        s.commands_denied = commands_denied;
        s.api_requests = api.requests();
        s.api_rejected = api.rejected();
        s.errors_total = errors_total;
        const auto cutoff = now() - std::chrono::minutes(1);
        while (!error_times.empty() && error_times.front() < cutoff) error_times.pop_front();
        s.errors_last_minute = static_cast<std::uint32_t>(error_times.size());
        s.recent_errors.assign(errors.begin(), errors.end());
        // Health
        if (state == ServerState::Failed) s.health_reasons.push_back("the server failed to start");
        else if (state == ServerState::Stopped) s.health_reasons.push_back("the server is stopped");
        if (state == ServerState::Stopped || state == ServerState::Failed) s.health = Health::Unhealthy;
        else {
            if (state != ServerState::Running) s.health_reasons.push_back(std::string("the server is ") + to_string(state));
            if (s.resources_failed > 0) s.health_reasons.push_back(std::to_string(s.resources_failed) + " resource(s) failed");
            if (s.cpu_percent >= cfg.cpu_warn_percent) s.health_reasons.push_back(std::format("CPU at {:.0f}%", s.cpu_percent));
            if (cfg.memory_warn_mb != 0 && s.working_set_bytes > cfg.memory_warn_mb * 1024 * 1024)
                s.health_reasons.push_back(std::format("memory {} MiB above the {} MiB threshold", s.working_set_bytes >> 20, cfg.memory_warn_mb));
            if (s.errors_last_minute >= cfg.errors_warn_per_minute)
                s.health_reasons.push_back(std::to_string(s.errors_last_minute) + " errors in the last minute");
            s.health = s.health_reasons.empty() ? Health::Ok : Health::Degraded;
        }
        return s;
    }

    // ---- admission -------------------------------------------------------------------------

    JoinDecision deny(const JoinRequest& r, ErrorCode code, std::string reason, std::string_view why) {
        ++joins_denied;
        log.log(LogLevel::Info, "access", "join denied", {{"identity", r.identity}, {"address", r.address}, {"why", std::string(why)}});
        return {false, code, std::move(reason)};
    }

    JoinDecision admit(const JoinRequest& r) {
        if (state != ServerState::Running) return deny(r, ErrorCode::InvalidState, "The server is not accepting players.", "not running");
        if (!valid_identity(r.identity)) return deny(r, ErrorCode::InvalidArgument, "Invalid player identity.", "invalid identity");
        // "api:" and "console:" identities belong to API keys and the console: a player must
        // never take their roles, whatever the application's identity provider allows.
        if (r.identity.starts_with("api:") || r.identity.starts_with("console:"))
            return deny(r, ErrorCode::InvalidArgument, "Invalid player identity.", "reserved identity provider");
        if (r.name.size() > 64 || r.password.size() > 256 || r.address.size() > 64)
            return deny(r, ErrorCode::InvalidArgument, "Invalid join request.", "oversized field");
        purge_expired_bans();
        for (const auto& b : bans)
            if (b.identity == r.identity) {
                std::string msg = "You are banned from this server";
                if (!b.reason.empty()) msg += ": " + b.reason;
                if (b.expires) msg += " (until " + iso(*b.expires) + ")";
                return deny(r, ErrorCode::PermissionDenied, msg + ".", "banned");
            }
        if (maintenance && !access.allowed(r.identity, perm::kJoinMaintenance))
            return deny(r, ErrorCode::PermissionDenied, maintenance_message, "maintenance");
        if (cfg.allowlist && !access.allowed(r.identity, perm::kAllowlistManage) &&
            std::none_of(allowlist.begin(), allowlist.end(), [&](const AllowlistEntry& a) { return a.identity == r.identity; }))
            return deny(r, ErrorCode::PermissionDenied, "You are not on this server's allowlist.", "not allowlisted");
        if (!cfg.password_hash.empty()) {
            const std::string key = r.address.empty() ? r.identity : r.address;
            const auto cutoff = now() - std::chrono::minutes(1);
            while (!global_password_failures.empty() && global_password_failures.front() < cutoff) global_password_failures.pop_front();
            auto known = password_failures.find(key);
            if (known != password_failures.end()) {
                while (!known->second.empty() && known->second.front() < cutoff) known->second.pop_front();
                if (known->second.size() >= kMaxPasswordFailures)
                    return deny(r, ErrorCode::LimitExceeded, "Too many wrong passwords. Try again in a minute.", "password attempts");
            }
            const std::string digest = sha256_hex(r.password);
            bool ok = !good_password_digest.empty() && detail::constant_time_equal(digest, good_password_digest);
            // Each wrong password costs one PBKDF2 on the game thread: bound them server-wide too.
            if (!ok && global_password_failures.size() >= kMaxGlobalPasswordFailures)
                return deny(r, ErrorCode::LimitExceeded, "Too many wrong passwords on this server. Try again in a minute.", "password attempts (server-wide)");
            if (!ok && verify_password(r.password, cfg.password_hash)) {
                ok = true;
                good_password_digest = digest; // later correct attempts cost one SHA-256, not PBKDF2
            }
            if (!ok) {
                password_failures[key].push_back(now());
                global_password_failures.push_back(now());
                if (password_failures.size() > kMaxPasswordFailureKeys) {
                    // Drop keys with no recent failure; if all are recent, drop the oldest half.
                    std::erase_if(password_failures, [&](const auto& kv) { return kv.second.empty() || kv.second.back() < cutoff; });
                    if (password_failures.size() > kMaxPasswordFailureKeys) {
                        std::vector<std::pair<steady::time_point, std::string>> by_age;
                        for (const auto& [k, v] : password_failures) by_age.emplace_back(v.back(), k);
                        std::sort(by_age.begin(), by_age.end());
                        for (std::size_t i = 0; i < by_age.size() / 2; ++i) password_failures.erase(by_age[i].second);
                    }
                }
                return deny(r, ErrorCode::PermissionDenied, "Wrong server password.", "wrong password");
            }
        }
        if (opt.sessions != nullptr && opt.sessions->sessions().size() >= cfg.max_players &&
            !access.allowed(r.identity, perm::kJoinFull))
            return deny(r, ErrorCode::LimitExceeded, "The server is full.", "full");
        ++joins_allowed;
        log.log(LogLevel::Info, "access", "join allowed", {{"identity", r.identity}, {"name", r.name}, {"address", r.address}});
        return {true, ErrorCode::None, {}};
    }

    // ---- commands --------------------------------------------------------------------------

    CommandResult execute(const Invoker& who, std::string_view line) {
        auto words = split_command_line(line);
        const std::string shown = log.redact(truncate(line, 256));
        if (!words || words.value().empty()) {
            record(who, "command", {}, "invalid", shown);
            return CommandResult::failure(words ? ErrorCode::InvalidArgument : words.error().code(),
                                          words ? "empty command" : words.error().message());
        }
        const auto& w = words.value();
        const Registered* cmd = nullptr;
        std::size_t used = 0;
        for (std::size_t n = std::min<std::size_t>(3, w.size()); n >= 1 && cmd == nullptr; --n) {
            std::string name;
            for (std::size_t i = 0; i < n; ++i) name += (i ? " " : "") + w[i];
            if (auto it = commands.find(name); it != commands.end()) {
                cmd = &it->second;
                used = n;
            }
        }
        if (cmd == nullptr) {
            record(who, "command " + truncate(w[0], 32), {}, "invalid", shown);
            return CommandResult::failure(ErrorCode::NotFound, "unknown command '" + truncate(w[0], 32) + "' (try help)");
        }
        const std::string action = "command " + cmd->spec.name;
        if (!valid_identity(who.identity)) {
            record({"anonymous", who.source, who.address}, action, {}, "denied", "invalid identity");
            ++commands_denied;
            return CommandResult::failure(ErrorCode::InvalidArgument, "invalid invoker identity");
        }
        if (!cmd->spec.permission.empty() && !access.allowed(who.identity, cmd->spec.permission)) {
            ++commands_denied;
            record(who, action, {}, "denied", shown);
            log.log(LogLevel::Warning, "admin", "command denied", {{"identity", who.identity}, {"command", cmd->spec.name}});
            return CommandResult::failure(ErrorCode::PermissionDenied, "permission '" + cmd->spec.permission + "' required");
        }
        auto args = parse_command_args(cmd->spec, std::vector<std::string>(w.begin() + static_cast<std::ptrdiff_t>(used), w.end()));
        if (!args) {
            record(who, action, {}, "invalid", shown);
            return CommandResult::failure(args.error().code(), args.error().message());
        }
        CommandResult result;
        try {
            result = cmd->handler(who, args.value());
        } catch (const std::exception& e) {
            error_event("command:" + cmd->spec.name, std::string("handler threw: ") + e.what());
            result = CommandResult::failure(ErrorCode::Internal, "internal error (see the server log)");
        } catch (...) {
            error_event("command:" + cmd->spec.name, "handler threw an exception");
            result = CommandResult::failure(ErrorCode::Internal, "internal error (see the server log)");
        }
        ++commands_executed;
        record(who, action, {}, result.ok() ? "ok" : (result.code == ErrorCode::PermissionDenied ? "denied" : "failed"),
               shown + (result.ok() ? "" : " -> " + result.message));
        log.log(LogLevel::Info, "admin", "command executed",
                {{"identity", who.identity}, {"source", to_string(who.source)}, {"command", cmd->spec.name}, {"result", to_string(result.code)}});
        return result;
    }

    Status add_command(CommandSpec spec, CommandHandler handler) {
        if (Status st = validate_command_spec(spec); !st) return st;
        if (!handler) return {ErrorCode::InvalidArgument, "handler is empty"};
        if (commands.contains(spec.name)) return {ErrorCode::AlreadyExists, "command '" + spec.name + "' already exists"};
        const std::string name = spec.name;
        commands.emplace(name, Registered{std::move(spec), std::move(handler)});
        return {};
    }

    // ---- bans, allowlist, roles ------------------------------------------------------------

    Status add_ban(const Invoker& by, std::string_view identity, std::optional<std::chrono::seconds> duration, std::string reason) {
        if (Status st = ensure_state(); !st) return st;
        if (!valid_identity(identity) || identity == kConsoleIdentity) return {ErrorCode::InvalidArgument, "invalid identity"};
        if (reason.size() > 512) return {ErrorCode::InvalidArgument, "reason longer than 512 characters"};
        if (by.identity == identity) return {ErrorCode::InvalidArgument, "you cannot ban yourself"};
        // A ban must not be a way around role management: nobody bans someone more privileged.
        if (!access.may_act_on(by.identity, identity))
            return {ErrorCode::PermissionDenied, std::string(identity) + " holds permissions you do not hold"};
        purge_expired_bans();
        if (std::any_of(bans.begin(), bans.end(), [&](const Ban& b) { return b.identity == identity; }))
            return {ErrorCode::AlreadyExists, std::string(identity) + " is already banned"};
        if (bans.size() >= 100'000) return {ErrorCode::LimitExceeded, "too many bans"};
        Ban b{std::string(identity), std::move(reason), by.identity, wall(), {}};
        if (duration) b.expires = b.created + *duration;
        bans.push_back(b);
        save();
        // Disconnect the banned player if online.
        if (opt.sessions != nullptr)
            for (const auto& s : opt.sessions->sessions())
                if (s.identity == identity) (void)opt.sessions->disconnect(s.session_id, b.reason.empty() ? "banned" : "banned: " + b.reason);
        record(by, "ban add", std::string(identity), "ok", (duration ? format_duration(*duration) : std::string("permanent")) + " " + b.reason);
        return {};
    }

    Status remove_ban(const Invoker& by, std::string_view identity) {
        if (Status st = ensure_state(); !st) return st;
        const auto before = bans.size();
        std::erase_if(bans, [&](const Ban& b) { return b.identity == identity; });
        if (bans.size() == before) return {ErrorCode::NotFound, std::string(identity) + " is not banned"};
        save();
        record(by, "ban remove", std::string(identity), "ok", {});
        return {};
    }

    Status allowlist_add(const Invoker& by, std::string_view identity) {
        if (Status st = ensure_state(); !st) return st;
        if (!valid_identity(identity) || identity == kConsoleIdentity) return {ErrorCode::InvalidArgument, "invalid identity"};
        if (std::any_of(allowlist.begin(), allowlist.end(), [&](const AllowlistEntry& a) { return a.identity == identity; }))
            return {ErrorCode::AlreadyExists, std::string(identity) + " is already on the allowlist"};
        if (allowlist.size() >= 100'000) return {ErrorCode::LimitExceeded, "allowlist full"};
        allowlist.push_back({std::string(identity), by.identity, wall()});
        save();
        record(by, "allowlist add", std::string(identity), "ok", {});
        return {};
    }

    Status allowlist_remove(const Invoker& by, std::string_view identity) {
        if (Status st = ensure_state(); !st) return st;
        const auto before = allowlist.size();
        std::erase_if(allowlist, [&](const AllowlistEntry& a) { return a.identity == identity; });
        if (allowlist.size() == before) return {ErrorCode::NotFound, std::string(identity) + " is not on the allowlist"};
        save();
        record(by, "allowlist remove", std::string(identity), "ok", {});
        return {};
    }

    Status role_change(const Invoker& by, std::string_view identity, std::string_view role, bool assign) {
        if (Status st = ensure_state(); !st) return st;
        Status st = assign ? access.assign_as(by.identity, identity, role) : access.revoke_as(by.identity, identity, role);
        record(by, assign ? "role assign" : "role revoke", std::string(identity),
               st ? "ok" : (st.code() == ErrorCode::PermissionDenied ? "denied" : "failed"),
               std::string(role) + (st ? "" : " -> " + st.message()));
        if (st) save();
        return st;
    }

    // ---- configuration reload --------------------------------------------------------------

    Result<ReloadReport> reload() {
        if (opt.config_file.empty()) return Status{ErrorCode::InvalidState, "the server was not created from a configuration file"};
        std::vector<ConfigDiagnostic> diags;
        auto fresh = load_server_config(opt.config_file, cfg.environment, &diags);
        if (!fresh) {
            for (const auto& d : diags)
                log.log(LogLevel::Error, "config", d.message, {{"file", d.file}, {"key", d.key}});
            return fresh.error();
        }
        ServerConfig& n = fresh.value();
        ReloadReport rep;
        auto restart_key = [&](bool changed, const char* key) {
            if (changed) rep.requires_restart.emplace_back(key);
        };
        restart_key(n.id != cfg.id, "server.id");
        restart_key(n.state_directory != cfg.state_directory, "server.state_directory (needs a new ServerManager)");
        restart_key(n.autostart_resources != cfg.autostart_resources, "server.autostart_resources");
        restart_key(n.game.address != cfg.game.address || n.game.port != cfg.game.port, "network");
        restart_key(n.assignments != cfg.assignments, "access.assignments");
        restart_key(redacted_config(n).find("roles")->dump() != redacted_config(cfg).find("roles")->dump(), "roles");
        restart_key(n.log_directory != cfg.log_directory || n.log_rotation.max_file_bytes != cfg.log_rotation.max_file_bytes ||
                        n.log_rotation.max_files != cfg.log_rotation.max_files,
                    "logging.directory/rotation (needs a new ServerManager)");
        restart_key(redacted_config(n).find("management_api")->dump() != redacted_config(cfg).find("management_api")->dump() ||
                        n.api_max_connections != cfg.api_max_connections || n.api_request_timeout != cfg.api_request_timeout ||
                        [&] {
                            if (n.api_keys.size() != cfg.api_keys.size()) return true;
                            for (std::size_t i = 0; i < n.api_keys.size(); ++i)
                                if (n.api_keys[i].sha256 != cfg.api_keys[i].sha256 || n.api_keys[i].name != cfg.api_keys[i].name) return true;
                            return false;
                        }(),
                    "management_api");
        auto apply = [&](bool changed, const char* key, auto&& fn) {
            if (!changed) return;
            fn();
            rep.applied.emplace_back(key);
        };
        apply(n.name != cfg.name, "server.name", [&] { cfg.name = n.name; });
        apply(n.description != cfg.description, "server.description", [&] { cfg.description = n.description; });
        apply(n.max_players != cfg.max_players, "server.max_players", [&] { cfg.max_players = n.max_players; });
        apply(n.password_hash != cfg.password_hash, "access.password_hash", [&] {
            cfg.password_hash = n.password_hash;
            good_password_digest.clear();
            log.add_secret(n.password_hash);
        });
        apply(n.allowlist != cfg.allowlist, "access.allowlist", [&] { cfg.allowlist = n.allowlist; });
        apply(n.maintenance != cfg.maintenance, "access.maintenance", [&] {
            cfg.maintenance = n.maintenance;
            maintenance = n.maintenance;
        });
        apply(n.maintenance_message != cfg.maintenance_message, "access.maintenance_message", [&] {
            cfg.maintenance_message = n.maintenance_message;
            maintenance_message = n.maintenance_message;
        });
        apply(n.grace != cfg.grace || n.restart_warnings != cfg.restart_warnings, "shutdown", [&] {
            cfg.grace = n.grace;
            cfg.restart_warnings = n.restart_warnings;
        });
        apply(n.log_level != cfg.log_level, "logging.level", [&] {
            cfg.log_level = n.log_level;
            log.set_level(n.log_level);
        });
        apply(n.cpu_warn_percent != cfg.cpu_warn_percent || n.memory_warn_mb != cfg.memory_warn_mb ||
                  n.errors_warn_per_minute != cfg.errors_warn_per_minute,
              "monitoring", [&] {
                  cfg.cpu_warn_percent = n.cpu_warn_percent;
                  cfg.memory_warn_mb = n.memory_warn_mb;
                  cfg.errors_warn_per_minute = n.errors_warn_per_minute;
              });
        // The rest applies at the next start() (or restart()); see apply_pending().
        if (!rep.requires_restart.empty()) pending = std::move(n);
        else pending.reset();
        return rep;
    }

    // ---- management API ----------------------------------------------------------------------

    detail::ApiResponse handle_api(const detail::ApiRequest& rq) {
        const Invoker who{rq.identity, InvocationSource::Api, rq.address};
        auto reply = [&](ErrorCode code, std::string_view message) {
            return detail::ApiResponse{http_status(code), api_error(code, message)};
        };
        auto guard = [&](std::string_view permission) -> std::optional<detail::ApiResponse> {
            // Successful reads are counted (api_requests), not audited: a polling dashboard
            // would otherwise push real administrative actions out of the trail.
            if (access.allowed(rq.identity, permission)) return std::nullopt;
            record(who, "api " + rq.method + " " + rq.path, {}, "denied", "permission '" + std::string(permission) + "' required");
            return reply(ErrorCode::PermissionDenied, "permission '" + std::string(permission) + "' required");
        };
        const std::string_view path = rq.path;
        const bool get = rq.method == "GET";
        auto method_check = [&](bool ok) -> std::optional<detail::ApiResponse> {
            if (ok) return std::nullopt;
            return detail::ApiResponse{405, api_error(ErrorCode::InvalidArgument, "method not allowed for this endpoint")};
        };
        if (!path.starts_with("/api/v1/")) return reply(ErrorCode::NotFound, "unknown endpoint (the API is under /api/v1/)");
        if (get && !rq.body.empty()) return reply(ErrorCode::InvalidArgument, "GET requests take no body");

        if (path == "/api/v1/status") {
            if (auto r = method_check(get)) return *r;
            if (auto r = guard(perm::kServerStatus)) return *r;
            const auto s = snapshot();
            return {200, api_ok(Json::object({{"id", s.server_id}, {"name", s.server_name}, {"environment", s.environment},
                                              {"state", to_string(s.state)}, {"uptime_s", s.uptime.count()},
                                              {"sessions", s.sessions}, {"capacity", s.max_players},
                                              {"maintenance", s.maintenance}, {"health", to_string(s.health)},
                                              {"restart_in_s", s.restart_in ? Json(s.restart_in->count()) : Json()}}))};
        }
        if (path == "/api/v1/health") {
            if (auto r = method_check(get)) return *r;
            if (auto r = guard(perm::kMonitorRead)) return *r;
            return {200, api_ok(to_json(snapshot()))};
        }
        if (path == "/api/v1/sessions") {
            if (auto r = method_check(get)) return *r;
            if (auto r = guard(perm::kPlayersList)) return *r;
            if (opt.sessions == nullptr) return reply(ErrorCode::Unavailable, "no session provider is connected");
            Json list = Json::array();
            for (const auto& s : opt.sessions->sessions()) list.push(to_json(s));
            return {200, api_ok(Json::object({{"sessions", list}}))};
        }
        if (path == "/api/v1/resources") {
            if (auto r = method_check(get)) return *r;
            if (auto r = guard(perm::kResourcesList)) return *r;
            if (opt.resources == nullptr) return reply(ErrorCode::Unavailable, "no resource controller is connected");
            Json list = Json::array();
            for (const auto& res : opt.resources->resources()) list.push(to_json(res));
            return {200, api_ok(Json::object({{"resources", list}}))};
        }
        if (path == "/api/v1/config") {
            if (auto r = method_check(get)) return *r;
            if (auto r = guard(perm::kConfigRead)) return *r;
            return {200, api_ok(redacted_config(cfg))};
        }
        if (path == "/api/v1/audit") {
            if (auto r = method_check(get)) return *r;
            if (auto r = guard(perm::kAuditRead)) return *r;
            std::size_t limit = 50;
            if (rq.query.starts_with("limit=")) {
                try {
                    limit = static_cast<std::size_t>(std::stoul(rq.query.substr(6)));
                } catch (...) {
                    return reply(ErrorCode::InvalidArgument, "limit must be a number");
                }
                if (limit < 1 || limit > 1000) return reply(ErrorCode::InvalidArgument, "limit must be 1-1000");
            } else if (!rq.query.empty()) {
                return reply(ErrorCode::InvalidArgument, "unknown query parameter");
            }
            Json list = Json::array();
            for (const auto& e : audit.recent(limit)) list.push(to_json(e));
            return {200, api_ok(Json::object({{"entries", list}}))};
        }
        if (path == "/api/v1/commands") {
            if (auto r = method_check(rq.method == "POST")) return *r;
            auto body = Json::parse(rq.body, {16 * 1024, 8});
            if (!body || !body.value().is_object()) return reply(ErrorCode::InvalidArgument, "body must be a JSON object");
            const Json& b = body.value();
            for (const auto& [k, v] : b.as_object())
                if (k != "line" && k != "command" && k != "args") return reply(ErrorCode::InvalidArgument, "unknown field '" + truncate(k, 32) + "'");
            std::string line;
            if (const Json* l = b.find("line")) {
                if (!l->is_string() || b.find("command") != nullptr || b.find("args") != nullptr)
                    return reply(ErrorCode::InvalidArgument, "give either \"line\" (a string) or \"command\" and \"args\"");
                line = l->as_string();
            } else if (const Json* c = b.find("command"); c != nullptr && c->is_string()) {
                line = c->as_string();
                if (const Json* a = b.find("args")) {
                    if (!a->is_array() || a->as_array().size() > 32) return reply(ErrorCode::InvalidArgument, "\"args\" must be an array of at most 32 strings");
                    for (const auto& arg : a->as_array()) {
                        if (!arg.is_string() || arg.as_string().size() > 512) return reply(ErrorCode::InvalidArgument, "\"args\" must contain strings");
                        line += " " + quote_arg(arg.as_string());
                    }
                }
            } else {
                return reply(ErrorCode::InvalidArgument, "missing \"line\" or \"command\"");
            }
            const CommandResult r = execute(who, line);
            if (!r.ok()) return reply(r.code, r.message);
            return {200, api_ok(Json::object({{"message", r.message}, {"result", r.data}}))};
        }
        return reply(ErrorCode::NotFound, "unknown endpoint");
    }

    Status schedule_restart(std::chrono::seconds delay, std::string reason) {
        if (state != ServerState::Running) return {ErrorCode::InvalidState, "the server is not running"};
        if (delay < std::chrono::seconds(1) || delay > std::chrono::hours(24 * 7)) return {ErrorCode::InvalidArgument, "delay must be 1 s to 7 days"};
        if (reason.size() > 256) return {ErrorCode::InvalidArgument, "reason longer than 256 characters"};
        restart_at = now() + delay;
        restart_reason = std::move(reason);
        next_warning = 0;
        // Warnings at or beyond the delay are covered by the announcement below.
        while (next_warning < cfg.restart_warnings.size() && cfg.restart_warnings[next_warning] >= delay) ++next_warning;
        announce("Server restart in " + format_duration(delay) + (restart_reason.empty() ? "" : ": " + restart_reason));
        log.log(LogLevel::Info, "server", "restart scheduled", {{"delay", format_duration(delay)}, {"reason", restart_reason}});
        return {};
    }

    void register_builtins();
};

// ---- built-in commands --------------------------------------------------------------------

void ServerManager::Impl::register_builtins() {
    auto add = [this](CommandSpec spec, CommandHandler h) {
        const Status st = add_command(std::move(spec), std::move(h));
        if (!st) log.log(LogLevel::Critical, "server", "built-in command rejected: " + st.message());
    };
    using A = ArgSpec;
    const auto ok = [](std::string m, Json d = {}) { return CommandResult::success(std::move(m), std::move(d)); };
    const auto fail = [](const Status& st) { return CommandResult::failure(st.code(), st.message()); };
    const auto no_sessions = [] { return CommandResult::failure(ErrorCode::Unavailable, "no session provider is connected"); };
    const auto no_resources = [] { return CommandResult::failure(ErrorCode::Unavailable, "no resource controller is connected"); };

    add({"help", "List the commands you may run, or describe one", "", {A{"command", ArgType::Text, false}}},
        [this, ok](const Invoker& who, const CommandArgs& a) {
            Json list = Json::array();
            std::string text;
            for (const auto& [name, c] : commands) {
                if (!c.spec.permission.empty() && !access.allowed(who.identity, c.spec.permission)) continue;
                if (a.has("command") && name != a.text("command")) continue;
                text += command_usage(c.spec) + "  - " + c.spec.description + "\n";
                list.push(Json::object({{"name", name}, {"usage", command_usage(c.spec)}, {"description", c.spec.description},
                                        {"permission", c.spec.permission}}));
            }
            if (a.has("command") && list.as_array().empty())
                return CommandResult::failure(ErrorCode::NotFound, "no such command, or you may not run it");
            return ok(text, Json::object({{"commands", list}}));
        });

    add({"status", "Server status and health", std::string(perm::kServerStatus), {}}, [this, ok](const Invoker&, const CommandArgs&) {
        const auto s = snapshot();
        std::string text = std::format("{} ({}) {}; {} / {} players; uptime {}; health {}", s.server_name, s.server_id,
                                       to_string(s.state), s.sessions, s.max_players, format_duration(s.uptime), to_string(s.health));
        if (s.maintenance) text += "; maintenance on";
        if (s.restart_in) text += "; restart in " + format_duration(*s.restart_in);
        for (const auto& r : s.health_reasons) text += "\n  " + r;
        return ok(text, to_json(s));
    });

    add({"players", "List connected players", std::string(perm::kPlayersList), {}},
        [this, ok, no_sessions](const Invoker&, const CommandArgs&) {
            if (opt.sessions == nullptr) return no_sessions();
            Json list = Json::array();
            std::string text;
            for (const auto& s : opt.sessions->sessions()) {
                list.push(to_json(s));
                text += std::format("{}  {}  {}  {} ms\n", s.session_id, s.identity, s.name, s.ping_ms);
            }
            return ok(text.empty() ? "no players connected" : text, Json::object({{"sessions", list}}));
        });

    add({"kick", "Disconnect a player's session", std::string(perm::kPlayersKick),
         {A{"session", ArgType::Word}, A{"reason", ArgType::Text, false}}},
        [this, ok, fail, no_sessions](const Invoker& who, const CommandArgs& a) {
            if (opt.sessions == nullptr) return no_sessions();
            const std::string reason = a.has("reason") ? a.text("reason") : "kicked by an administrator";
            std::string identity;
            for (const auto& s : opt.sessions->sessions())
                if (s.session_id == a.text("session")) identity = s.identity;
            if (identity.empty()) return CommandResult::failure(ErrorCode::NotFound, "no session '" + a.text("session") + "'");
            if (!access.may_act_on(who.identity, identity))
                return CommandResult::failure(ErrorCode::PermissionDenied, identity + " is more privileged than you");
            if (Status st = opt.sessions->disconnect(a.text("session"), reason); !st) return fail(st);
            return ok("kicked " + identity, Json::object({{"session", a.text("session")}, {"identity", identity}}));
        });

    add({"announce", "Send a message to every player", std::string(perm::kServerAnnounce), {A{"message", ArgType::Text}}},
        [this, ok, no_sessions](const Invoker&, const CommandArgs& a) {
            if (opt.sessions == nullptr) return no_sessions();
            announce(a.text("message"));
            return ok("announced");
        });

    add({"allowlist add", "Add an identity to the allowlist", std::string(perm::kAllowlistManage), {A{"identity", ArgType::Identity}}},
        [this, ok, fail](const Invoker& who, const CommandArgs& a) {
            if (Status st = allowlist_add(who, a.text("identity")); !st) return fail(st);
            return ok("added " + a.text("identity") + " to the allowlist");
        });
    add({"allowlist remove", "Remove an identity from the allowlist", std::string(perm::kAllowlistManage), {A{"identity", ArgType::Identity}}},
        [this, ok, fail](const Invoker& who, const CommandArgs& a) {
            if (Status st = allowlist_remove(who, a.text("identity")); !st) return fail(st);
            return ok("removed " + a.text("identity") + " from the allowlist");
        });
    add({"allowlist list", "Show the allowlist", std::string(perm::kAllowlistRead), {}}, [this, ok](const Invoker&, const CommandArgs&) {
        Json list = Json::array();
        std::string text = std::string("allowlist is ") + (cfg.allowlist ? "enforced" : "not enforced") + "\n";
        for (const auto& e : allowlist) {
            list.push(Json::object({{"identity", e.identity}, {"by", e.by}, {"added", iso(e.added)}}));
            text += e.identity + "\n";
        }
        return ok(text, Json::object({{"enforced", cfg.allowlist}, {"entries", list}}));
    });

    add({"ban add", "Ban an identity, optionally for a time (30m, 7d)", std::string(perm::kBansManage),
         {A{"identity", ArgType::Identity}, A{"duration", ArgType::Duration, false}, A{"reason", ArgType::Text, false}}},
        [this, ok, fail](const Invoker& who, const CommandArgs& a) {
            std::optional<std::chrono::seconds> d;
            if (a.has("duration")) d = a.duration("duration");
            if (Status st = add_ban(who, a.text("identity"), d, a.text("reason")); !st) return fail(st);
            return ok("banned " + a.text("identity") + (d ? " for " + format_duration(*d) : std::string(" permanently")));
        });
    add({"ban remove", "Lift a ban", std::string(perm::kBansManage), {A{"identity", ArgType::Identity}}},
        [this, ok, fail](const Invoker& who, const CommandArgs& a) {
            if (Status st = remove_ban(who, a.text("identity")); !st) return fail(st);
            return ok("unbanned " + a.text("identity"));
        });
    add({"ban list", "Show active bans", std::string(perm::kBansRead), {}}, [this, ok](const Invoker&, const CommandArgs&) {
        purge_expired_bans();
        Json list = Json::array();
        std::string text;
        for (const auto& b : bans) {
            list.push(Json::object({{"identity", b.identity}, {"reason", b.reason}, {"by", b.by}, {"created", iso(b.created)},
                                    {"expires", b.expires ? Json(iso(*b.expires)) : Json()}}));
            text += b.identity + (b.expires ? " until " + iso(*b.expires) : std::string(" permanent")) + (b.reason.empty() ? "" : ": " + b.reason) + "\n";
        }
        return ok(text.empty() ? "no bans" : text, Json::object({{"bans", list}}));
    });

    add({"resource list", "List resources and their states", std::string(perm::kResourcesList), {}},
        [this, ok, no_resources](const Invoker&, const CommandArgs&) {
            if (opt.resources == nullptr) return no_resources();
            Json list = Json::array();
            std::string text;
            for (const auto& r : opt.resources->resources()) {
                list.push(to_json(r));
                text += r.id + " " + r.version + " " + r.state + (r.last_error.empty() ? "" : " (" + truncate(r.last_error, 80) + ")") + "\n";
            }
            return ok(text, Json::object({{"resources", list}}));
        });
    for (const char* verb : {"start", "stop", "restart"}) {
        add({std::string("resource ") + verb, std::string("Resource: ") + verb, std::string(perm::kResourcesManage), {A{"id", ArgType::Word}}},
            [this, ok, fail, no_resources, v = std::string(verb)](const Invoker& who, const CommandArgs& a) {
                if (opt.resources == nullptr) return no_resources();
                Status st = v == "start" ? opt.resources->start(a.text("id")) : v == "stop" ? opt.resources->stop(a.text("id"))
                                                                                            : opt.resources->restart(a.text("id"));
                record(who, "resource " + v, a.text("id"), st ? "ok" : "failed", st.message());
                if (!st) return fail(st);
                return ok("resource " + a.text("id") + ": " + v + " done");
            });
    }

    add({"restart schedule", "Restart the server after a delay, with warnings", std::string(perm::kServerRestart),
         {A{"delay", ArgType::Duration}, A{"reason", ArgType::Text, false}}},
        [this, ok, fail](const Invoker&, const CommandArgs& a) {
            if (Status st = schedule_restart(a.duration("delay"), a.text("reason")); !st) return fail(st);
            return ok("restart in " + format_duration(a.duration("delay")));
        });
    add({"restart cancel", "Cancel a scheduled restart", std::string(perm::kServerRestart), {}},
        [this, ok](const Invoker&, const CommandArgs&) {
            if (!restart_at) return CommandResult::failure(ErrorCode::NotFound, "no restart is scheduled");
            restart_at.reset();
            announce("The scheduled restart was cancelled.");
            return ok("restart cancelled");
        });

    add({"maintenance on", "Turn maintenance mode on (only staff can join)", std::string(perm::kServerMaintenance),
         {A{"message", ArgType::Text, false}}},
        [this, ok](const Invoker& who, const CommandArgs& a) {
            maintenance = true;
            if (a.has("message")) maintenance_message = a.text("message");
            record(who, "maintenance on", {}, "ok", maintenance_message);
            return ok("maintenance on");
        });
    add({"maintenance off", "Turn maintenance mode off", std::string(perm::kServerMaintenance), {}},
        [this, ok](const Invoker& who, const CommandArgs&) {
            maintenance = false;
            record(who, "maintenance off", {}, "ok", {});
            return ok("maintenance off");
        });

    add({"role list", "List roles and their permissions", std::string(perm::kRolesRead), {}}, [this, ok](const Invoker&, const CommandArgs&) {
        Json list = Json::array();
        std::string text;
        for (const auto& r : access.roles()) {
            Json perms = Json::array();
            std::string ptext;
            for (const auto& p : r.permissions) {
                perms.push(p);
                ptext += (ptext.empty() ? "" : ", ") + p;
            }
            list.push(Json::object({{"name", r.name}, {"description", r.description}, {"inherits", r.inherits},
                                    {"builtin", r.builtin}, {"permissions", perms}}));
            text += r.name + (r.inherits.empty() ? "" : " (inherits " + r.inherits + ")") + ": " + ptext + "\n";
        }
        return ok(text, Json::object({{"roles", list}}));
    });
    add({"role show", "Show an identity's roles and permissions", std::string(perm::kRolesRead), {A{"identity", ArgType::Identity}}},
        [this, ok](const Invoker&, const CommandArgs& a) {
            Json roles = Json::array(), perms = Json::array();
            for (const auto& r : access.roles_of(a.text("identity"))) roles.push(r);
            for (const auto& p : access.permissions_of(a.text("identity"))) perms.push(p);
            return ok(a.text("identity") + ": " + roles.dump(), Json::object({{"identity", a.text("identity")}, {"roles", roles}, {"permissions", perms}}));
        });
    add({"role assign", "Give an identity a role", std::string(perm::kRolesManage), {A{"identity", ArgType::Identity}, A{"role", ArgType::Word}}},
        [this, ok, fail](const Invoker& who, const CommandArgs& a) {
            if (Status st = role_change(who, a.text("identity"), a.text("role"), true); !st) return fail(st);
            return ok(a.text("identity") + " now has role " + a.text("role"));
        });
    add({"role revoke", "Take a role from an identity", std::string(perm::kRolesManage), {A{"identity", ArgType::Identity}, A{"role", ArgType::Word}}},
        [this, ok, fail](const Invoker& who, const CommandArgs& a) {
            if (Status st = role_change(who, a.text("identity"), a.text("role"), false); !st) return fail(st);
            return ok(a.text("identity") + " no longer has role " + a.text("role"));
        });

    add({"config show", "Show the configuration (secrets hidden)", std::string(perm::kConfigRead), {}},
        [this, ok](const Invoker&, const CommandArgs&) {
            Json c = redacted_config(cfg);
            return ok(c.dump(), c);
        });
    add({"config reload", "Re-read the configuration files; safe changes apply now", std::string(perm::kConfigManage), {}},
        [this, ok, fail](const Invoker& who, const CommandArgs&) {
            auto r = reload();
            if (!r) {
                record(who, "config reload", {}, "failed", r.error().message());
                return fail(r.error());
            }
            Json applied = Json::array(), pending = Json::array();
            for (const auto& k : r.value().applied) applied.push(k);
            for (const auto& k : r.value().requires_restart) pending.push(k);
            record(who, "config reload", {}, "ok", "applied " + applied.dump() + "; after restart " + pending.dump());
            return ok("applied: " + applied.dump() + "; requires a restart: " + pending.dump(),
                      Json::object({{"applied", applied}, {"requires_restart", pending}}));
        });

    add({"audit", "Show recent administrative actions", std::string(perm::kAuditRead),
         {A{"count", ArgType::Integer, false, "", 1, 1000}}},
        [this, ok](const Invoker&, const CommandArgs& a) {
            Json list = Json::array();
            std::string text;
            for (const auto& e : audit.recent(static_cast<std::size_t>(a.integer("count", 20)))) {
                list.push(to_json(e));
                text += iso(e.time) + " " + e.actor + " " + e.action + " " + e.target + " " + e.outcome + "\n";
            }
            return ok(text, Json::object({{"entries", list}}));
        });
}

// ---- public API ---------------------------------------------------------------------------

namespace {

Status validate(const ServerConfig& c) {
    auto bad = [](std::string m) { return Status{ErrorCode::InvalidConfig, std::move(m)}; };
    if (c.id.size() < 8 || c.id.size() > 64 ||
        !std::all_of(c.id.begin(), c.id.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-'; }))
        return bad("server.id must be 8-64 characters of a-z, 0-9 and '-'");
    if (c.name.empty() || c.name.size() > 64) return bad("server.name must be 1-64 characters");
    if (c.description.size() > 512) return bad("server.description longer than 512 characters");
    if (c.max_players < 1 || c.max_players > 4096) return bad("server.max_players must be 1-4096");
    if (c.grace > std::chrono::seconds(600) || c.grace.count() < 0) return bad("shutdown.grace_seconds must be 0-600");
    if (c.log_rotation.max_file_bytes < 1024 || c.log_rotation.max_files < 1 || c.log_rotation.max_files > 100)
        return bad("invalid log rotation");
    if (c.api_enabled) {
        const auto a = detail::parse_address(c.api.address);
        if (!a) return bad("management_api.address must be an IP address");
        if (!a->loopback && !c.api_allow_remote) return bad("management_api: a non-loopback address needs allow_remote");
        if (c.api_keys.empty()) return bad("management_api: enabled without keys");
        if (c.api_max_connections < 1 || c.api_max_connections > 64) return bad("management_api.max_connections must be 1-64");
        if (c.api_requests_per_minute < 1 || c.api_auth_failures_per_minute < 1) return bad("management_api rate limits must be positive");
    }
    for (const auto& k : c.api_keys)
        if (k.sha256.size() != 64) return bad("management_api.keys: sha256 must be 64 hex digits");
    return {};
}

} // namespace

Result<std::unique_ptr<ServerManager>> ServerManager::create(ServerOptions options) {
    if (Status st = validate(options.config); !st) return st;
    auto impl = std::make_unique<Impl>(std::move(options));
    Impl& m = *impl;
    m.log.set_level(m.cfg.log_level);
    for (auto& s : m.opt.log_sinks) m.log.add_sink(s);
    for (auto& s : m.opt.audit_sinks) m.audit.add_sink(s);
    if (m.opt.log_to_files) {
        auto server_log = RotatingFileSink::open(m.cfg.log_directory / "server.log", m.cfg.log_rotation);
        if (!server_log) return server_log.error();
        m.log.add_sink(server_log.value());
        auto audit_log = RotatingFileSink::open(m.cfg.log_directory / "audit.log", m.cfg.log_rotation);
        if (!audit_log) return audit_log.error();
        m.audit.add_sink(audit_log.value());
    }
    if (!m.cfg.password_hash.empty()) m.log.add_secret(m.cfg.password_hash);
    for (const auto& role : m.cfg.roles)
        if (Status st = m.access.define_role(role); !st) return Status{ErrorCode::InvalidConfig, "roles: " + st.message()};
    for (const auto& [id, roles] : m.cfg.assignments)
        for (const auto& r : roles)
            if (Status st = m.access.assign(id, r, true); !st && st.code() != ErrorCode::AlreadyExists)
                return Status{ErrorCode::InvalidConfig, "access.assignments: " + st.message()};
    m.try_load();
    if (!m.state_loaded)
        m.log.log(LogLevel::Error, "state", "cannot load the persisted state; start() fails until it is fixed", {{"error", m.state_error}});
    m.register_builtins();
    m.log.log(LogLevel::Info, "server", "server manager created",
              {{"id", m.cfg.id}, {"name", m.cfg.name}, {"environment", m.cfg.environment},
               {"version", std::format("{}.{}.{}", MSIX_SERVER_VERSION_MAJOR, MSIX_SERVER_VERSION_MINOR, MSIX_SERVER_VERSION_PATCH)}});
    return std::unique_ptr<ServerManager>(new ServerManager(std::move(impl)));
}

ServerManager::ServerManager(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ServerManager::~ServerManager() {
    (void)impl_->stop("server shutting down", false, std::chrono::seconds(0));
    impl_->api.stop();
    impl_->log.flush();
}

Status ServerManager::start() { return impl_->start(); }
Status ServerManager::stop(std::string_view reason) { return impl_->stop(reason, false, impl_->cfg.grace); }
Status ServerManager::restart(std::string_view reason) { return impl_->restart(reason); }

Status ServerManager::schedule_restart(std::chrono::seconds delay, std::string reason) {
    return impl_->schedule_restart(delay, std::move(reason));
}

Status ServerManager::cancel_restart() {
    if (!impl_->restart_at) return {ErrorCode::NotFound, "no restart is scheduled"};
    impl_->restart_at.reset();
    impl_->announce("The scheduled restart was cancelled.");
    return {};
}

std::optional<std::chrono::seconds> ServerManager::restart_in() const {
    if (!impl_->restart_at) return std::nullopt;
    return std::max(std::chrono::seconds(0), std::chrono::duration_cast<std::chrono::seconds>(*impl_->restart_at - impl_->now()));
}

void ServerManager::set_restart_handler(std::function<void(const std::string&)> handler) { impl_->restart_handler = std::move(handler); }

void ServerManager::update() {
    Impl& m = *impl_;
    if (m.api.running()) {
        m.in_api_process = true;
        m.api.process([&m](const detail::ApiRequest& rq) { return m.handle_api(rq); });
        m.in_api_process = false;
        m.after_api_process();
    }
    if (m.state == ServerState::Running) m.tick_restart();
    if (steady::now() - m.cpu_sample_at >= std::chrono::seconds(1)) m.sample_cpu();
}

ServerState ServerManager::state() const { return impl_->state; }

Status ServerManager::add_component(std::shared_ptr<IServerComponent> component) {
    Impl& m = *impl_;
    if (!component) return {ErrorCode::InvalidArgument, "component is empty"};
    if (m.state != ServerState::Stopped && m.state != ServerState::Failed) return {ErrorCode::InvalidState, "add components while stopped"};
    const std::string name = component->name();
    if (name.empty() || name.size() > 64) return {ErrorCode::InvalidArgument, "component name must be 1-64 characters"};
    for (const auto& c : m.components)
        if (c->name() == name) return {ErrorCode::AlreadyExists, "component '" + name + "' already added"};
    m.components.push_back(std::move(component));
    return {};
}

JoinDecision ServerManager::admit(const JoinRequest& request) { return impl_->admit(request); }

Status ServerManager::set_maintenance(bool on, std::string message) {
    if (message.size() > 256) return {ErrorCode::InvalidArgument, "message longer than 256 characters"};
    impl_->maintenance = on;
    if (!message.empty()) impl_->maintenance_message = std::move(message);
    impl_->log.log(LogLevel::Info, "server", on ? "maintenance on" : "maintenance off");
    return {};
}

bool ServerManager::maintenance() const { return impl_->maintenance; }

Status ServerManager::add_ban(const Invoker& by, std::string_view identity, std::optional<std::chrono::seconds> duration, std::string reason) {
    return impl_->add_ban(by, identity, duration, std::move(reason));
}
Status ServerManager::remove_ban(const Invoker& by, std::string_view identity) { return impl_->remove_ban(by, identity); }
std::vector<Ban> ServerManager::bans() const {
    impl_->purge_expired_bans();
    return impl_->bans;
}
Status ServerManager::allowlist_add(const Invoker& by, std::string_view identity) { return impl_->allowlist_add(by, identity); }
Status ServerManager::allowlist_remove(const Invoker& by, std::string_view identity) { return impl_->allowlist_remove(by, identity); }
std::vector<AllowlistEntry> ServerManager::allowlist() const { return impl_->allowlist; }

Status ServerManager::register_command(CommandSpec spec, CommandHandler handler) {
    return impl_->add_command(std::move(spec), std::move(handler));
}

CommandResult ServerManager::execute(const Invoker& invoker, std::string_view line) { return impl_->execute(invoker, line); }

std::vector<CommandSpec> ServerManager::commands() const {
    std::vector<CommandSpec> out;
    for (const auto& [n, c] : impl_->commands) out.push_back(c.spec);
    return out;
}

AccessControl& ServerManager::access() { return impl_->access; }
Status ServerManager::assign_role(const Invoker& by, std::string_view identity, std::string_view role) {
    return impl_->role_change(by, identity, role, true);
}
Status ServerManager::revoke_role(const Invoker& by, std::string_view identity, std::string_view role) {
    return impl_->role_change(by, identity, role, false);
}
Logger& ServerManager::logger() { return impl_->log; }
AuditLog& ServerManager::audit() { return impl_->audit; }
MonitorSnapshot ServerManager::snapshot() { return impl_->snapshot(); }
void ServerManager::report_error(std::string_view source, std::string_view message) { impl_->error_event(source, message); }
const ServerConfig& ServerManager::config() const { return impl_->cfg; }
Result<ReloadReport> ServerManager::reload_config() { return impl_->reload(); }
std::uint16_t ServerManager::api_port() const { return impl_->api.port(); }

} // namespace msix::server
