// The resource system. See docs/SCRIPTING_ARCHITECTURE.md for the design.
#include "msix/scripting/resource_manager.hpp"

#include "paths.hpp"

#include <algorithm>
#include <deque>
#include <exception>
#include <format>
#include <functional>
#include <set>
#include <unordered_map>

namespace msix::script {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

const std::vector<std::string> kBaseline = {"log",     "events.listen",  "events.emit", "timers",
                                            "exports", "resources.call", "files.read"};
const std::set<std::string, std::less<>> kReservedNative = {"log",     "on",        "off",   "emit",   "has_permission",
                                                            "timer",   "commands",  "exports", "resources", "files",
                                                            "config",  "resource"};
const std::vector<std::string> kReservedEventPrefixes = {"resource.", "player.", "server.", "session.", "host.", "gameplay."};
const std::set<std::string_view> kLuaKeywords = {"and",   "break", "do",  "else", "elseif", "end",    "false",
                                                 "for",   "function", "goto", "if", "in",   "local",  "nil",
                                                 "not",   "or",    "repeat", "return", "then", "true", "until", "while"};
constexpr std::size_t kMaxQueuedEvents = 100'000;
constexpr std::size_t kMaxLoggedErrorBytes = 4096;
constexpr int kMaxFinishRounds = 8;

bool valid_name(std::string_view s, std::size_t max_len, bool allow_dots, bool allow_colon = false) {
    if (s.empty() || s.size() > max_len) return false;
    if (!(s.front() >= 'a' && s.front() <= 'z')) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
                        (allow_dots && c == '.') || (allow_colon && c == ':');
        if (!ok) return false;
    }
    return !(allow_dots && (s.back() == '.' || s.find("..") != std::string_view::npos));
}

bool valid_export_name(std::string_view s) {
    if (s.empty() || s.size() > 64 || kLuaKeywords.contains(s)) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!(alpha || (i > 0 && c >= '0' && c <= '9'))) return false;
    }
    return true;
}

/// Approximate C++ heap size of a value (queue accounting).
std::size_t approx_bytes(const Value& v) {
    std::size_t n = sizeof(Value);
    switch (v.kind()) {
    case Value::Kind::String: n += v.as_string().size(); break;
    case Value::Kind::Array:
        for (const auto& e : v.as_array()) n += approx_bytes(e);
        break;
    case Value::Kind::Map:
        for (const auto& e : v.as_map()) n += sizeof(MapEntry) - sizeof(Value) + e.key.size() + approx_bytes(e.value);
        break;
    default: break;
    }
    return n;
}

/// Text from a script for the server log: at most 4 KiB, and continuation lines indented
/// so a script cannot forge log lines (audit S-L3).
std::string log_safe(std::string_view text) {
    std::string out;
    const bool cut = text.size() > kMaxLoggedErrorBytes;
    if (cut) text = text.substr(0, kMaxLoggedErrorBytes);
    out.reserve(text.size() + 16);
    for (char c : text) {
        if (c == '\r') continue;
        out += c;
        if (c == '\n') out += "    ";
    }
    if (cut) out += " [truncated]";
    return out;
}

} // namespace

struct ResourceManager::Impl {
    struct Resource;

    /// IResourceHost for one running resource: every script request passes through here.
    class Host final : public IResourceHost {
    public:
        Host(Impl& impl, Resource& r) : impl_(impl), r_(r) {}
        [[nodiscard]] const ResourceManifest& manifest() const override { return r_.manifest; }
        [[nodiscard]] const Value& config() const override { return r_.config; }
        [[nodiscard]] bool has_permission(std::string_view p) const override { return r_.permissions.contains(p); }
        [[nodiscard]] std::vector<std::string> native_functions() const override {
            std::vector<std::string> out;
            for (const auto& [name, n] : impl_.natives) out.push_back(name);
            return out;
        }
        void log(LogLevel level, std::string_view message) override { impl_.script_log(r_, level, message); }
        Result<std::uint64_t> add_listener(std::string_view event, CallbackId cb) override {
            return impl_.add_listener(r_, event, cb);
        }
        Status remove_listener(std::uint64_t id) override { return impl_.remove_listener(r_, id); }
        Status emit(std::string_view event, Value payload) override { return impl_.script_emit(r_, event, std::move(payload)); }
        Result<std::uint64_t> add_timer(CallbackId cb, std::chrono::milliseconds delay, bool repeat) override {
            return impl_.add_timer(r_, cb, delay, repeat);
        }
        Status cancel_timer(std::uint64_t id) override { return impl_.cancel_timer(r_, id); }
        Status register_command(std::string_view name, std::string_view description, CallbackId cb) override {
            return impl_.register_command(r_, name, description, cb);
        }
        Status define_export(std::string_view name, CallbackId cb, const std::vector<std::string>* allowed) override {
            return impl_.define_export(r_, name, cb, allowed);
        }
        Result<Value> call_export(std::string_view resource, std::string_view name, Value::Array args) override {
            return impl_.call_export(r_, resource, name, std::move(args));
        }
        Result<Value> call_native(std::string_view function, Value::Array args) override {
            return impl_.call_native(r_, function, std::move(args));
        }
        Result<std::string> read_file(std::string_view path) override {
            if (!r_.permissions.contains("files.read")) return Status{ErrorCode::PermissionDenied, "permission 'files.read' required"};
            return detail::read_inside(r_.manifest.directory, path, impl_.cfg.limits.max_file_bytes);
        }

    private:
        Impl& impl_;
        Resource& r_;
    };

    struct Resource {
        ResourceManifest manifest;
        ResourceState state = ResourceState::Stopped;
        std::string last_error;
        std::set<std::string, std::less<>> permissions;
        Value config;
        std::unique_ptr<Host> host;
        std::unique_ptr<IScriptContext> context;
        std::uint64_t errors_total = 0;
        std::uint32_t starts = 0;
        struct Error {
            Clock::time_point at;
            std::size_t weight;
        };
        std::deque<Error> recent_errors;
        Clock::duration failed_time{};      ///< Real time spent in calls that failed.
        Clock::duration last_failed{};      ///< That of the call that failed last.
        std::deque<Clock::time_point> recent_starts;
        double log_tokens = 0;
        Clock::time_point log_refill{};
        std::uint64_t log_dropped = 0;
        std::uint64_t used_tick = 0;        ///< Tick that `used` belongs to.
        Clock::duration used{};             ///< Script time in that tick (real clock).
    };

    struct Listener {
        std::string resource, event;
        CallbackId callback = 0;
    };
    struct Timer {
        std::string resource;
        CallbackId callback = 0;
        Clock::time_point due{};
        std::chrono::milliseconds interval{0};
        bool repeat = false;
    };
    struct Command {
        std::string resource, description;
        CallbackId callback = 0;
    };
    struct Native {
        std::string permission, description;
        NativeFunction function;
    };
    struct Export {
        CallbackId callback = 0;
        bool restricted = false;
        std::vector<std::string> allowed;
    };
    /// An event's payload, shared by the pieces of an event whose delivery was split
    /// across updates (time budget). Script payloads are counted in the queue quota
    /// until the last piece is gone.
    struct Payload {
        std::string source;
        Value value;
        std::size_t bytes = 0;
        bool counted = false;
    };
    struct QueuedEvent {
        std::string event;
        std::shared_ptr<const Payload> payload;
        std::vector<std::uint64_t> targets; ///< Listener ids still to call; empty: all at dispatch time.
    };
    enum class OpKind : std::uint8_t { Start, Stop, Restart, Fail, StopAll };
    struct DeferredOp {
        OpKind kind;
        std::string resource, reason;
    };

    /// Marks a call into scripts, observers or the log sink: lifecycle requests made
    /// meanwhile are deferred, events queued. The outermost public call runs the deferred
    /// work when it ends (finish()).
    struct Scope {
        Impl& impl;
        explicit Scope(Impl& i) : impl(i) { ++impl.depth; }
        ~Scope() { --impl.depth; }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };

    ManagerConfig cfg;
    std::map<std::string, std::unique_ptr<IScriptRuntime>, std::less<>> runtimes;
    std::map<std::string, Native, std::less<>> natives;
    std::map<std::string, std::unique_ptr<Resource>, std::less<>> resources;
    std::vector<Diagnostic> diags;
    std::map<std::uint64_t, Listener> listeners;
    std::unordered_map<std::string, std::vector<std::uint64_t>> by_event;
    std::map<std::uint64_t, Timer> timers;
    std::map<std::string, Command, std::less<>> commands;
    std::map<std::pair<std::string, std::string>, Export> exports;
    std::deque<QueuedEvent> host_queue;  ///< Host and lifecycle events; delivered first, no quota.
    std::deque<QueuedEvent> queue;       ///< Events emitted by scripts.
    std::map<std::string, std::size_t, std::less<>> queued_bytes; ///< Per source resource.
    std::size_t queued_bytes_total = 0;
    std::vector<DeferredOp> deferred;
    IResourceObserver* observer = nullptr;
    std::uint64_t next_id = 1;
    int depth = 0;           ///< Calls into scripts, observers and the log sink in progress.
    int call_depth = 0;      ///< Nested cross-resource export calls.
    bool finishing = false;
    bool destroying = false;
    std::uint64_t tick = 0;                  ///< Counts budgeted public calls.
    Clock::time_point tick_deadline{};       ///< Real time at which this call's budget ends.

    explicit Impl(ManagerConfig c) : cfg(std::move(c)) {
        if (!cfg.clock) cfg.clock = [] { return Clock::now(); };
        runtimes.emplace("lua", create_lua_runtime());
    }

    Clock::time_point now() const { return cfg.clock(); }

    /// A sink or observer must not break the manager's state by throwing (audit A-L2).
    void log(LogLevel level, std::string_view resource, std::string_view message) {
        if (!cfg.log || level < cfg.log_level) return;
        Scope s(*this);
        try {
            cfg.log(level, resource, message);
        } catch (...) {
        }
    }

    template <class F>
    void notify(F&& f) {
        if (observer == nullptr) return;
        Scope s(*this);
        try {
            f(*observer);
        } catch (...) {
            // An observer's exception is not the manager's to handle.
        }
    }

    Resource* find(std::string_view id) {
        auto it = resources.find(id);
        return it == resources.end() ? nullptr : it->second.get();
    }
    const Resource* find(std::string_view id) const {
        auto it = resources.find(id);
        return it == resources.end() ? nullptr : it->second.get();
    }
    static bool running(const Resource* r) { return r != nullptr && r->state == ResourceState::Started && r->context; }

    // ---- time budget (audit S-C5) -------------------------------------------------------------

    void begin_tick() {
        ++tick;
        tick_deadline = Clock::now() + cfg.limits.time_per_update;
    }
    bool budget_exhausted() const { return Clock::now() >= tick_deadline; }
    bool over_share(const Resource& r) const {
        return r.used_tick == tick && r.used >= cfg.limits.resource_time_per_update;
    }
    /// Every call into a running resource's scripts goes through here: it notes how long the
    /// failed ones took (record_error).
    static Result<Value> invoke(Resource& r, CallbackId cb, const Value::Array& args) {
        const auto t0 = Clock::now();
        auto res = r.context->invoke(cb, args);
        if (!res) {
            r.last_failed = Clock::now() - t0;
            r.failed_time += r.last_failed;
        }
        return res;
    }
    /// Invokes a callback and charges the time to the resource's share of this tick.
    Result<Value> timed_invoke(Resource& r, CallbackId cb, const Value::Array& args) {
        const auto t0 = Clock::now();
        Result<Value> res = Value();
        {
            Scope s(*this);
            res = invoke(r, cb, args);
        }
        if (r.used_tick != tick) {
            r.used_tick = tick;
            r.used = {};
        }
        r.used += Clock::now() - t0;
        return res;
    }

    // ---- notifications ----------------------------------------------------------------------

    void set_state(Resource& r, ResourceState to, const std::string& reason) {
        const ResourceState from = r.state;
        r.state = to;
        if (from == to) return;
        // Copies: an observer must not see references into a resource (audit A-H3).
        const std::string id = r.manifest.id;
        const std::string why = reason;
        log(LogLevel::Info, id, std::format("{} -> {}{}{}", to_string(from), to_string(to), why.empty() ? "" : ": ", why));
        notify([&](IResourceObserver& o) { o.on_state_changed(id, from, to, why); });
    }

    void record_error(Resource& r, std::string context, const Status& st) {
        ++r.errors_total;
        r.last_error = context + ": " + log_safe(st.message());
        log(LogLevel::Error, r.manifest.id, r.last_error);
        const ScriptErrorInfo info{r.manifest.id, std::move(context), st};
        notify([&](IResourceObserver& o) { o.on_script_error(info); });
        // The window counts the time outside failed calls, and a failed call that held the server
        // for seconds (the real-time ceiling) counts as several: otherwise a script that hangs
        // for 5 s in every call would never have enough errors in one window to be stopped.
        const auto t = now() - r.failed_time;
        r.recent_errors.push_back({t, 1 + static_cast<std::size_t>(r.last_failed / std::chrono::seconds(1))});
        r.last_failed = {};
        while (!r.recent_errors.empty() && t - r.recent_errors.front().at > cfg.limits.error_window) r.recent_errors.pop_front();
        std::size_t weight = 0;
        for (const auto& e : r.recent_errors) weight += e.weight;
        if (r.state == ResourceState::Started && cfg.limits.errors_before_stop != 0 &&
            weight >= cfg.limits.errors_before_stop) {
            deferred.push_back({OpKind::Fail, r.manifest.id,
                                std::format("{} script errors within {} s", r.recent_errors.size(), cfg.limits.error_window.count())});
        }
    }

    void script_log(Resource& r, LogLevel level, std::string_view message) {
        // Token bucket per resource: a script cannot flood the server log.
        const auto t = now();
        const double rate = cfg.limits.log_lines_per_second;
        const double cap = 2 * rate;
        if (r.log_refill == Clock::time_point{}) {
            r.log_tokens = cap;
            r.log_refill = t;
        }
        r.log_tokens = std::min(cap, r.log_tokens + std::chrono::duration<double>(t - r.log_refill).count() * rate);
        r.log_refill = t;
        if (r.log_tokens < 1.0) {
            ++r.log_dropped;
            return;
        }
        r.log_tokens -= 1.0;
        if (r.log_dropped != 0) {
            log(LogLevel::Warning, r.manifest.id, std::format("{} log lines dropped (rate limit)", r.log_dropped));
            r.log_dropped = 0;
        }
        log(level, r.manifest.id, log_safe(message));
    }

    // ---- host API for scripts -----------------------------------------------------------------

    Status require(const Resource& r, std::string_view permission) const {
        if (r.permissions.contains(permission)) return {};
        return {ErrorCode::PermissionDenied, "permission '" + std::string(permission) + "' required"};
    }

    std::uint32_t count_listeners(const std::string& id) const {
        return static_cast<std::uint32_t>(std::count_if(listeners.begin(), listeners.end(),
                                                         [&](const auto& kv) { return kv.second.resource == id; }));
    }
    std::uint32_t count_timers(const std::string& id) const {
        return static_cast<std::uint32_t>(
            std::count_if(timers.begin(), timers.end(), [&](const auto& kv) { return kv.second.resource == id; }));
    }
    std::uint32_t count_commands(const std::string& id) const {
        return static_cast<std::uint32_t>(
            std::count_if(commands.begin(), commands.end(), [&](const auto& kv) { return kv.second.resource == id; }));
    }
    std::uint32_t count_exports(const std::string& id) const {
        return static_cast<std::uint32_t>(
            std::count_if(exports.begin(), exports.end(), [&](const auto& kv) { return kv.first.first == id; }));
    }

    Result<std::uint64_t> add_listener(Resource& r, std::string_view event, CallbackId cb) {
        if (Status st = require(r, "events.listen"); !st) return st;
        if (!valid_name(event, 64, true, true)) return Status{ErrorCode::InvalidArgument, "invalid event name '" + std::string(event) + "'"};
        if (count_listeners(r.manifest.id) >= cfg.limits.max_listeners) return Status{ErrorCode::LimitExceeded, "too many listeners"};
        const std::uint64_t id = next_id++;
        listeners.emplace(id, Listener{r.manifest.id, std::string(event), cb});
        by_event[std::string(event)].push_back(id);
        return id;
    }

    void erase_listener(std::uint64_t id) {
        auto it = listeners.find(id);
        if (it == listeners.end()) return;
        auto& v = by_event[it->second.event];
        v.erase(std::remove(v.begin(), v.end(), id), v.end());
        if (v.empty()) by_event.erase(it->second.event);
        listeners.erase(it);
    }

    Status remove_listener(Resource& r, std::uint64_t id) {
        auto it = listeners.find(id);
        if (it == listeners.end() || it->second.resource != r.manifest.id) return {ErrorCode::NotFound, "unknown listener"};
        const CallbackId cb = it->second.callback;
        erase_listener(id);
        if (r.context) r.context->release(cb);
        return {};
    }

    void release_payload(const std::shared_ptr<const Payload>& p) {
        // Called when the last queued piece of an event is gone.
        if (!p || !p->counted) return;
        auto it = queued_bytes.find(p->source);
        if (it != queued_bytes.end()) {
            it->second -= std::min(it->second, p->bytes);
            if (it->second == 0) queued_bytes.erase(it);
        }
        queued_bytes_total -= std::min(queued_bytes_total, p->bytes);
    }

    Status script_emit(Resource& r, std::string_view event, Value payload) {
        if (Status st = require(r, "events.emit"); !st) return st;
        if (!valid_name(event, 64, true, true)) return {ErrorCode::InvalidArgument, "invalid event name '" + std::string(event) + "'"};
        for (const auto& p : kReservedEventPrefixes)
            if (event.starts_with(p)) return {ErrorCode::PermissionDenied, "event names starting with '" + p + "' are reserved for the server"};
        if (queue.size() >= kMaxQueuedEvents) return {ErrorCode::LimitExceeded, "event queue full"};
        // Queued payloads live outside the script's memory limit: cap them (audit S-C3).
        const std::size_t bytes = approx_bytes(payload) + event.size() + r.manifest.id.size() + sizeof(Payload) + sizeof(QueuedEvent);
        auto& mine = queued_bytes[r.manifest.id];
        if (mine + bytes > cfg.limits.max_queued_bytes_per_resource || queued_bytes_total + bytes > cfg.limits.max_queued_bytes) {
            if (mine == 0) queued_bytes.erase(r.manifest.id);
            return {ErrorCode::LimitExceeded, "event queue quota exceeded (events waiting for the next update)"};
        }
        mine += bytes;
        queued_bytes_total += bytes;
        auto p = std::make_shared<Payload>(Payload{r.manifest.id, std::move(payload), bytes, true});
        queue.push_back({std::string(event), std::move(p), {}});
        return {};
    }

    void host_event(std::string event, std::string source, Value payload) {
        if (host_queue.size() >= kMaxQueuedEvents) {
            log(LogLevel::Warning, "", "host event queue full; dropped '" + event + "'");
            return;
        }
        host_queue.push_back({std::move(event), std::make_shared<Payload>(Payload{std::move(source), std::move(payload), 0, false}), {}});
    }

    Result<std::uint64_t> add_timer(Resource& r, CallbackId cb, std::chrono::milliseconds delay, bool repeat) {
        if (Status st = require(r, "timers"); !st) return st;
        if (delay > std::chrono::hours(24)) return Status{ErrorCode::InvalidArgument, "timer delay longer than 24 h"};
        if (repeat && delay < std::chrono::milliseconds(1)) return Status{ErrorCode::InvalidArgument, "repeating timers need an interval of at least 1 ms"};
        if (count_timers(r.manifest.id) >= cfg.limits.max_timers) return Status{ErrorCode::LimitExceeded, "too many timers"};
        const std::uint64_t id = next_id++;
        timers.emplace(id, Timer{r.manifest.id, cb, now() + delay, delay, repeat});
        return id;
    }

    Status cancel_timer(Resource& r, std::uint64_t id) {
        auto it = timers.find(id);
        if (it == timers.end() || it->second.resource != r.manifest.id) return {ErrorCode::NotFound, "unknown timer"};
        const CallbackId cb = it->second.callback;
        timers.erase(it);
        if (r.context) r.context->release(cb);
        return {};
    }

    Status register_command(Resource& r, std::string_view name, std::string_view description, CallbackId cb) {
        if (Status st = require(r, "commands.register"); !st) return st;
        if (!valid_name(name, 32, false)) return {ErrorCode::InvalidArgument, "invalid command name '" + std::string(name) + "'"};
        if (description.size() > 256) return {ErrorCode::InvalidArgument, "command description longer than 256 characters"};
        if (auto it = commands.find(name); it != commands.end())
            return {ErrorCode::AlreadyExists, "command '" + std::string(name) + "' is already registered by " + it->second.resource};
        if (count_commands(r.manifest.id) >= cfg.limits.max_commands) return {ErrorCode::LimitExceeded, "too many commands"};
        commands.emplace(std::string(name), Command{r.manifest.id, std::string(description), cb});
        return {};
    }

    Status define_export(Resource& r, std::string_view name, CallbackId cb, const std::vector<std::string>* allowed) {
        if (Status st = require(r, "exports"); !st) return st;
        if (!valid_export_name(name)) return {ErrorCode::InvalidArgument, "invalid export name '" + std::string(name) + "'"};
        if (allowed != nullptr)
            for (const auto& id : *allowed)
                if (!valid_resource_id(id)) return {ErrorCode::InvalidArgument, "invalid resource id '" + id + "' in allow list"};
        const auto key = std::make_pair(r.manifest.id, std::string(name));
        if (exports.contains(key)) return {ErrorCode::AlreadyExists, "export '" + std::string(name) + "' already defined"};
        if (count_exports(r.manifest.id) >= cfg.limits.max_exports) return {ErrorCode::LimitExceeded, "too many exports"};
        exports.emplace(key, Export{cb, allowed != nullptr, allowed != nullptr ? *allowed : std::vector<std::string>{}});
        return {};
    }

    Result<Value> call_export(Resource& caller, std::string_view target_id, std::string_view name, Value::Array args) {
        if (Status st = require(caller, "resources.call"); !st) return st;
        const auto& deps = caller.manifest.dependencies;
        if (std::none_of(deps.begin(), deps.end(), [&](const Dependency& d) { return d.id == target_id; }))
            return Status{ErrorCode::PermissionDenied, "a resource may only call exports of resources it depends on ('" +
                                                           std::string(target_id) + "' is not a dependency)"};
        Resource* target = find(target_id);
        if (!running(target)) return Status{ErrorCode::InvalidState, "resource '" + std::string(target_id) + "' is not running"};
        auto it = exports.find(std::make_pair(std::string(target_id), std::string(name)));
        if (it == exports.end())
            return Status{ErrorCode::NotFound, "resource '" + std::string(target_id) + "' has no export '" + std::string(name) + "'"};
        const Export& ex = it->second;
        if (ex.restricted && std::find(ex.allowed.begin(), ex.allowed.end(), caller.manifest.id) == ex.allowed.end())
            return Status{ErrorCode::PermissionDenied, "export '" + std::string(name) + "' of " + std::string(target_id) +
                                                           " does not allow calls from " + caller.manifest.id};
        if (call_depth >= static_cast<int>(cfg.limits.max_call_depth)) return Status{ErrorCode::LimitExceeded, "export calls nested too deeply"};
        const CallbackId cb = ex.callback;
        ++call_depth;
        auto r = invoke(*target, cb, args);
        --call_depth;
        if (!r) {
            record_error(*target, "export " + std::string(name), r.error());
            return Status{r.error().code(), "export '" + std::string(name) + "' of " + std::string(target_id) +
                                                " failed: " + r.error().message()};
        }
        return r;
    }

    Result<Value> call_native(Resource& r, std::string_view name, Value::Array args) {
        auto it = natives.find(name);
        if (it == natives.end()) return Status{ErrorCode::NotFound, "unknown function '" + std::string(name) + "'"};
        if (!it->second.permission.empty())
            if (Status st = require(r, it->second.permission); !st)
                return Status{ErrorCode::PermissionDenied, std::string(name) + " requires permission '" + it->second.permission + "'"};
        try {
            return it->second.function(NativeCall{r.manifest.id, it->first}, args);
        } catch (const std::exception& e) {
            return Status{ErrorCode::ScriptError, std::string(name) + " failed: " + e.what()};
        } catch (...) {
            return Status{ErrorCode::ScriptError, std::string(name) + " failed: unknown exception"};
        }
    }

    // ---- resources, discovery, dependencies -----------------------------------------------------

    Result<std::unique_ptr<Resource>> load(const fs::path& dir) {
        std::vector<ManifestWarning> warnings;
        auto m = load_manifest(dir, &warnings);
        if (!m) return m.error();
        for (const auto& w : warnings) log(LogLevel::Warning, m.value().id, w.message);
        auto r = std::make_unique<Resource>();
        r->manifest = std::move(m).value();
        return r;
    }

    static std::string folder_name(const fs::path& dir) {
        fs::path d = dir.lexically_normal();
        if (!d.has_filename()) d = d.parent_path();
        return detail::utf8(d.filename());
    }

    bool known_directory(const fs::path& dir) const {
        std::error_code ec;
        for (const auto& [id, r] : resources)
            if (fs::equivalent(r->manifest.directory, dir, ec)) return true;
        return false;
    }

    Status add(const fs::path& dir) {
        auto r = load(dir);
        if (!r) {
            diags.push_back({dir, {}, r.error()});
            log(LogLevel::Error, "", detail::utf8(dir) + ": " + r.error().message());
            return r.error();
        }
        const std::string id = r.value()->manifest.id;
        // An id belongs to the folder of that name, so grants for an id cannot be claimed
        // by another folder (audit S-M1).
        if (const std::string folder = folder_name(r.value()->manifest.directory); folder != id) {
            Status st{ErrorCode::InvalidManifest, "the folder of resource '" + id + "' must be named '" + id + "' (is '" + folder + "')"};
            diags.push_back({dir, id, st});
            log(LogLevel::Error, id, st.message());
            return st;
        }
        if (Resource* existing = find(id)) {
            std::error_code ec;
            if (fs::equivalent(existing->manifest.directory, r.value()->manifest.directory, ec)) return {};
            Status st{ErrorCode::AlreadyExists, "resource id '" + id + "' is also used by " + detail::utf8(existing->manifest.directory)};
            diags.push_back({dir, id, st});
            log(LogLevel::Error, id, st.message());
            return st;
        }
        resources.emplace(id, std::move(r).value());
        return {};
    }

    /// Resolves `id` and its dependencies into start order (dependencies first). Fresh
    /// manifests are loaded for resources that are not running, so edits take effect.
    Status resolve(const std::string& id, std::vector<std::string>& order, std::vector<std::string>& path, bool reload) {
        if (std::find(path.begin(), path.end(), id) != path.end()) {
            std::string cycle;
            for (auto it = std::find(path.begin(), path.end(), id); it != path.end(); ++it) cycle += *it + " -> ";
            return {ErrorCode::DependencyCycle, "dependency cycle: " + cycle + id};
        }
        if (std::find(order.begin(), order.end(), id) != order.end()) return {};
        Resource* r = find(id);
        if (r == nullptr) return {ErrorCode::DependencyMissing, "'" + id + "' is not installed"};
        if (reload && r->state != ResourceState::Started) {
            auto fresh = load(r->manifest.directory);
            if (!fresh) return fresh.error();
            if (fresh.value()->manifest.id != id)
                return {ErrorCode::InvalidManifest, "resource id changed on disk ('" + fresh.value()->manifest.id + "'); re-discover"};
            r->manifest = std::move(fresh.value()->manifest);
        }
        path.push_back(id);
        for (const auto& d : r->manifest.dependencies) {
            const Resource* dep = find(d.id);
            if (dep == nullptr) {
                path.pop_back();
                return {ErrorCode::DependencyMissing, "'" + id + "' requires '" + d.id + "' (" + d.requirement.text() + "), which is not installed"};
            }
            if (Status st = resolve(d.id, order, path, reload); !st) {
                path.pop_back();
                return st;
            }
            if (!d.requirement.matches(find(d.id)->manifest.version)) {
                path.pop_back();
                return {ErrorCode::DependencyVersion, "'" + id + "' requires '" + d.id + "' " + d.requirement.text() +
                                                          ", but version " + find(d.id)->manifest.version.to_string() + " is installed"};
            }
        }
        path.pop_back();
        order.push_back(id);
        return {};
    }

    /// Running resources that depend on `id`, directly or indirectly, in stop order: every
    /// resource comes before the resources it depends on (post-order, audit A-H1).
    std::vector<std::string> running_dependents(const std::string& id) const {
        std::vector<std::string> out;
        std::set<std::string, std::less<>> seen;
        std::function<void(const std::string&)> visit = [&](const std::string& target) {
            for (const auto& [rid, r] : resources) {
                if (r->state != ResourceState::Started && r->state != ResourceState::Starting) continue;
                const auto& deps = r->manifest.dependencies;
                if (std::none_of(deps.begin(), deps.end(), [&](const Dependency& d) { return d.id == target; })) continue;
                if (!seen.insert(rid).second) continue;
                visit(rid);       // the resources that need `rid` are stopped before it
                out.push_back(rid);
            }
        };
        visit(id);
        return out;
    }

    Value load_config(Resource& r, Status& error) {
        Value config{Value::Map{}};
        if (!r.manifest.config_file.empty()) {
            auto text = detail::read_inside(r.manifest.directory, r.manifest.config_file, cfg.limits.max_file_bytes);
            if (!text) {
                error = {text.error().code(), "config '" + r.manifest.config_file + "': " + text.error().message()};
                return config;
            }
            auto parsed = parse_toml(text.value(), r.manifest.config_file);
            if (!parsed) {
                error = {ErrorCode::InvalidManifest, parsed.error().message()};
                return config;
            }
            config = std::move(parsed).value();
        }
        if (auto it = cfg.config_overrides.find(r.manifest.id); it != cfg.config_overrides.end())
            for (const auto& e : it->second.as_map()) config.set(e.key, e.value);
        return config;
    }

    std::set<std::string, std::less<>> effective_permissions(const ResourceManifest& m) const {
        std::set<std::string, std::less<>> out(kBaseline.begin(), kBaseline.end());
        const auto granted_specific = cfg.grants.find(m.id);
        for (const auto& p : m.permissions) {
            const bool all = std::find(cfg.grant_to_all.begin(), cfg.grant_to_all.end(), p) != cfg.grant_to_all.end();
            const bool one = granted_specific != cfg.grants.end() &&
                             std::find(granted_specific->second.begin(), granted_specific->second.end(), p) !=
                                 granted_specific->second.end();
            if (all || one) out.insert(p);
        }
        return out;
    }

    ExecutionLimits limits_for(const ResourceManifest& m) const {
        ExecutionLimits l;
        l.memory_bytes = cfg.limits.memory_bytes;
        if (m.limits.memory_bytes != 0) l.memory_bytes = std::min(l.memory_bytes, m.limits.memory_bytes);
        l.instructions_per_call = cfg.limits.instructions_per_call;
        if (m.limits.instructions_per_call != 0)
            l.instructions_per_call = std::min(l.instructions_per_call, m.limits.instructions_per_call);
        l.time_per_call = cfg.limits.time_per_call;
        l.start_instructions = cfg.limits.start_instructions;
        l.start_time = cfg.limits.start_time;
        l.max_value_bytes = cfg.limits.max_value_bytes;
        return l;
    }

    /// Removes everything a resource registered and destroys its script instance.
    void teardown(Resource& r) {
        const std::string& id = r.manifest.id;
        for (auto it = listeners.begin(); it != listeners.end();) {
            const auto next = std::next(it);
            if (it->second.resource == id) erase_listener(it->first);
            it = next;
        }
        std::erase_if(timers, [&](const auto& kv) { return kv.second.resource == id; });
        std::erase_if(commands, [&](const auto& kv) { return kv.second.resource == id; });
        std::erase_if(exports, [&](const auto& kv) { return kv.first.first == id; });
        r.context.reset(); // closes the script instance (finalizers run under a budget)
        r.host.reset();
    }

    void start_failed(Resource& r, const Status& st) {
        ++r.errors_total;
        r.last_error = "start: " + log_safe(st.message());
        log(LogLevel::Error, r.manifest.id, r.last_error);
        const ScriptErrorInfo info{r.manifest.id, "start", st};
        notify([&](IResourceObserver& o) { o.on_script_error(info); });
        set_state(r, ResourceState::Failed, st.message());
    }

    Status start_one(Resource& r) {
        if (r.state == ResourceState::Started) return {};
        auto rt = runtimes.find(r.manifest.runtime);
        if (rt == runtimes.end()) {
            Status st{ErrorCode::UnsupportedRuntime, "runtime '" + r.manifest.runtime + "' is not available"};
            start_failed(r, st);
            return st;
        }
        // A resource that restarts itself, or a host restarting a crashing one, must not
        // keep the server busy (audit A-H2).
        const auto t = now();
        while (!r.recent_starts.empty() && t - r.recent_starts.front() >= std::chrono::minutes(1)) r.recent_starts.pop_front();
        if (cfg.limits.max_starts_per_minute != 0 && r.recent_starts.size() >= cfg.limits.max_starts_per_minute) {
            Status st{ErrorCode::LimitExceeded, std::format("started {} times within a minute", r.recent_starts.size())};
            start_failed(r, st);
            return st;
        }
        r.recent_starts.push_back(t);
        set_state(r, ResourceState::Starting, {});
        Status config_error;
        r.config = load_config(r, config_error);
        r.permissions = effective_permissions(r.manifest);
        for (const auto& p : r.manifest.permissions)
            if (!r.permissions.contains(p)) log(LogLevel::Warning, r.manifest.id, "permission '" + p + "' requested but not granted");
        Status st = config_error;
        if (st) {
            r.host = std::make_unique<Host>(*this, r);
            auto ctx = rt->second->create_context(*r.host, limits_for(r.manifest));
            if (!ctx) {
                st = ctx.error();
            } else {
                r.context = std::move(ctx).value();
                Scope s(*this);
                st = r.context->run_scripts();
            }
        }
        if (!st) {
            teardown(r);
            start_failed(r, st);
            return st;
        }
        ++r.starts;
        r.recent_errors.clear();
        set_state(r, ResourceState::Started, {});
        host_event("resource.started", r.manifest.id, Value::map({{"id", r.manifest.id}}));
        return {};
    }

    void stop_one(Resource& r, ResourceState final_state, const std::string& reason) {
        if (r.state != ResourceState::Started && r.state != ResourceState::Starting) {
            if (final_state == ResourceState::Failed && r.state == ResourceState::Stopped) set_state(r, final_state, reason);
            return;
        }
        set_state(r, ResourceState::Stopping, reason);
        // The resource's own "resource.stop" handlers run first, under normal limits.
        std::vector<std::uint64_t> ids;
        if (auto it = by_event.find("resource.stop"); it != by_event.end()) ids = it->second;
        const Value::Array args{Value::map({{"id", r.manifest.id}})};
        for (const auto id : ids) {
            auto l = listeners.find(id);
            if (l == listeners.end() || l->second.resource != r.manifest.id || !r.context) continue;
            Result<Value> res = Value();
            {
                Scope s(*this);
                res = invoke(r, l->second.callback, args);
            }
            if (!res) record_error(r, "event resource.stop", res.error());
        }
        teardown(r);
        if (final_state == ResourceState::Failed) r.last_error = reason;
        set_state(r, final_state, reason);
        host_event("resource.stopped", r.manifest.id, Value::map({{"id", r.manifest.id}}));
    }

    /// `failed`: resources that already failed within this request; they are not retried
    /// for every resource that depends on them (audit A-M2).
    Status do_start(const std::string& id, std::set<std::string, std::less<>>* failed = nullptr) {
        std::vector<std::string> order, path;
        if (Status st = resolve(id, order, path, true); !st) {
            if (Resource* r = find(id)) {
                r->last_error = st.message();
                if (r->state != ResourceState::Started) set_state(*r, ResourceState::Failed, st.message());
            }
            log(LogLevel::Error, id, st.message());
            if (failed != nullptr) failed->insert(id);
            return st;
        }
        for (const auto& rid : order) {
            Resource* r = find(rid);
            Status st;
            if (r == nullptr) st = {ErrorCode::NotFound, "'" + rid + "' was removed"};
            else if (failed != nullptr && failed->contains(rid)) st = {ErrorCode::DependencyFailed, "'" + rid + "' failed to start"};
            else st = start_one(*r);
            if (!st) {
                if (failed != nullptr) failed->insert(rid);
                if (rid == id) return st;
                Status dep{ErrorCode::DependencyFailed, "dependency '" + rid + "' failed to start: " + st.message()};
                if (Resource* target = find(id)) {
                    target->last_error = dep.message();
                    set_state(*target, ResourceState::Failed, dep.message());
                }
                if (failed != nullptr) failed->insert(id);
                return dep;
            }
        }
        return {};
    }

    Status do_stop(const std::string& id, ResourceState final_state, const std::string& reason) {
        if (find(id) == nullptr) return {ErrorCode::NotFound, "unknown resource '" + id + "'"};
        for (const auto& dep : running_dependents(id))
            if (Resource* d = find(dep)) stop_one(*d, ResourceState::Stopped, "dependency '" + id + "' stopped");
        if (Resource* r = find(id)) stop_one(*r, final_state, reason);
        return {};
    }

    Status do_restart(const std::string& id) {
        if (find(id) == nullptr) return {ErrorCode::NotFound, "unknown resource '" + id + "'"};
        std::vector<std::string> dependents = running_dependents(id);
        if (Status st = do_stop(id, ResourceState::Stopped, "restart"); !st) return st;
        std::set<std::string, std::less<>> failed;
        Status result = do_start(id, &failed);
        if (!result) return result; // the dependents stay stopped: they could not start without it
        // Dependents were stopped dependents-first; start them dependencies-first.
        for (auto it = dependents.rbegin(); it != dependents.rend(); ++it) {
            Status st = do_start(*it, &failed);
            if (result && !st) result = st;
        }
        return result;
    }

    void do_stop_all() {
        // Repeatedly stop a running resource that no other running resource depends on.
        for (std::size_t guard = 0; guard <= resources.size(); ++guard) {
            std::string victim;
            for (const auto& [id, r] : resources) {
                if (r->state != ResourceState::Started) continue;
                if (running_dependents(id).empty()) {
                    victim = id;
                    break;
                }
            }
            if (victim.empty()) break;
            (void)do_stop(victim, ResourceState::Stopped, "stopped");
        }
    }

    // ---- events, timers, deferred work ------------------------------------------------------

    /// Delivers one event. Listeners of resources over their time share, and every listener
    /// left when the budget runs out, are moved to `carry` (delivered in a later update).
    void dispatch(QueuedEvent& e, std::vector<QueuedEvent>& carry) {
        std::vector<std::uint64_t> ids;
        if (e.targets.empty()) {
            auto it = by_event.find(e.event);
            if (it == by_event.end()) return;
            ids = it->second; // handlers may add or remove listeners
        } else {
            ids = std::move(e.targets);
        }
        // Built once per event, not per listener (audit A-L7).
        const Value::Array args{e.payload->value, Value::map({{"event", e.event}, {"source", e.payload->source}})};
        std::vector<std::uint64_t> later;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (budget_exhausted()) {
                later.insert(later.end(), ids.begin() + static_cast<std::ptrdiff_t>(i), ids.end());
                break;
            }
            auto l = listeners.find(ids[i]);
            if (l == listeners.end()) continue;
            Resource* r = find(l->second.resource);
            if (!running(r)) continue;
            if (over_share(*r)) {
                later.push_back(ids[i]);
                continue;
            }
            const CallbackId cb = l->second.callback;
            auto res = timed_invoke(*r, cb, args);
            if (!res) record_error(*r, "event " + e.event, res.error());
        }
        if (!later.empty()) carry.push_back({e.event, e.payload, std::move(later)});
    }

    void run_timers() {
        const auto t = now();
        std::vector<std::pair<Clock::time_point, std::uint64_t>> due;
        for (const auto& [id, timer] : timers)
            if (timer.due <= t) due.emplace_back(timer.due, id);
        std::sort(due.begin(), due.end());
        for (const auto& [when, id] : due) {
            if (budget_exhausted()) break; // the rest stay due for the next update
            auto it = timers.find(id);
            if (it == timers.end()) continue;
            Resource* r = find(it->second.resource);
            if (!running(r) || over_share(*r)) continue;
            const CallbackId cb = it->second.callback;
            const bool repeat = it->second.repeat;
            if (repeat) {
                // Fixed rate, but never a burst of catch-up calls after a stall.
                it->second.due += it->second.interval;
                if (it->second.due <= t) it->second.due = t + it->second.interval;
            } else {
                timers.erase(it);
            }
            auto res = timed_invoke(*r, cb, {});
            if (!res) record_error(*r, "timer", res.error());
            // A one-shot timer's callback is released here; a repeating timer's only when it
            // is cancelled or its resource stops (audit A-L1: never twice).
            if (!repeat && r->context) r->context->release(cb);
        }
    }

    void run_op(const DeferredOp& op) {
        switch (op.kind) {
        case OpKind::Start: (void)do_start(op.resource); break;
        case OpKind::Stop: (void)do_stop(op.resource, ResourceState::Stopped, "stopped"); break;
        case OpKind::Restart: (void)do_restart(op.resource); break;
        case OpKind::StopAll: do_stop_all(); break;
        case OpKind::Fail: {
            Resource* r = find(op.resource);
            if (r != nullptr && r->state == ResourceState::Started) (void)do_stop(op.resource, ResourceState::Failed, op.reason);
            break;
        }
        }
    }

    /// Runs deferred lifecycle requests and queued events; called when no script runs.
    void finish() {
        if (depth != 0 || finishing) return;
        struct Guard {
            bool& flag;
            explicit Guard(bool& f) : flag(f) { flag = true; }
            ~Guard() { flag = false; }
        } guard(finishing);
        std::uint32_t processed = 0; // script events dispatched by this call (bounded)
        std::vector<QueuedEvent> carry_host, carry_script;
        for (int round = 0; round < kMaxFinishRounds; ++round) {
            bool did = false;
            // Only the operations queued so far: operations they queue run in the next
            // round, and at most kMaxFinishRounds rounds run per call (audit A-H2).
            std::vector<DeferredOp> ops = std::move(deferred);
            deferred.clear();
            for (const auto& op : ops) {
                did = true;
                if (!destroying) run_op(op);
            }
            while (!host_queue.empty() && !budget_exhausted()) {
                QueuedEvent e = std::move(host_queue.front());
                host_queue.pop_front();
                dispatch(e, carry_host);
                did = true;
            }
            while (!queue.empty() && processed < cfg.limits.max_events_per_update && !budget_exhausted()) {
                QueuedEvent e = std::move(queue.front());
                queue.pop_front();
                dispatch(e, carry_script);
                if (e.payload.use_count() == 1) release_payload(e.payload);
                ++processed;
                did = true;
            }
            // Events beyond the cap or the time budget stay queued for the next update():
            // a ping-pong of events between resources cannot stall the server.
            if (!did || processed >= cfg.limits.max_events_per_update || budget_exhausted()) break;
        }
        // Undelivered pieces go first next time, in their original order.
        queue.insert(queue.begin(), std::make_move_iterator(carry_script.begin()), std::make_move_iterator(carry_script.end()));
        host_queue.insert(host_queue.begin(), std::make_move_iterator(carry_host.begin()), std::make_move_iterator(carry_host.end()));
    }

    Status lifecycle(OpKind kind, std::string_view id) {
        if (destroying) return {ErrorCode::InvalidState, "the resource manager is being destroyed"};
        if (find(id) == nullptr) return {ErrorCode::NotFound, "unknown resource '" + std::string(id) + "'"};
        if (depth != 0 || finishing) {
            // Requested from inside a script, native function or observer: run it once the
            // current call has returned, so no script instance is destroyed while it runs.
            deferred.push_back({kind, std::string(id), {}});
            return {};
        }
        begin_tick();
        Status st;
        switch (kind) {
        case OpKind::Start: st = do_start(std::string(id)); break;
        case OpKind::Stop: st = do_stop(std::string(id), ResourceState::Stopped, "stopped"); break;
        case OpKind::Restart: st = do_restart(std::string(id)); break;
        case OpKind::Fail:
        case OpKind::StopAll: break;
        }
        finish();
        return st;
    }

    ResourceInfo info(const Resource& r) const {
        ResourceInfo i;
        i.id = r.manifest.id;
        i.name = r.manifest.name;
        i.description = r.manifest.description;
        i.version = r.manifest.version;
        i.directory = r.manifest.directory;
        i.runtime = r.manifest.runtime;
        i.state = r.state;
        i.dependencies = r.manifest.dependencies;
        i.permissions_requested = r.manifest.permissions;
        for (const auto& p : effective_permissions(r.manifest)) i.permissions_effective.push_back(p);
        i.last_error = r.last_error;
        i.memory_bytes = r.context ? r.context->memory_used() : 0;
        i.listeners = count_listeners(r.manifest.id);
        i.timers = count_timers(r.manifest.id);
        i.commands = count_commands(r.manifest.id);
        i.exports = count_exports(r.manifest.id);
        i.errors_total = r.errors_total;
        i.starts = r.starts;
        return i;
    }
};

// ---- public API ---------------------------------------------------------------------------------

const std::vector<std::string>& baseline_permissions() { return kBaseline; }

Result<std::unique_ptr<ResourceManager>> ResourceManager::create(ManagerConfig config) {
    const Limits& l = config.limits;
    if (l.memory_bytes < 64 * 1024) return Status{ErrorCode::InvalidArgument, "limits.memory_bytes must be at least 64 KiB"};
    if (l.instructions_per_call < 1000 || l.start_instructions < 1000)
        return Status{ErrorCode::InvalidArgument, "instruction limits must be at least 1000"};
    if (l.time_per_call.count() <= 0 || l.start_time.count() <= 0) return Status{ErrorCode::InvalidArgument, "time limits must be positive"};
    if (l.time_per_update.count() <= 0 || l.resource_time_per_update.count() <= 0 || l.resource_time_per_update > l.time_per_update)
        return Status{ErrorCode::InvalidArgument, "time_per_update and resource_time_per_update must be positive, the share not larger"};
    if (l.max_value_bytes < 1024 || l.max_file_bytes < 1024) return Status{ErrorCode::InvalidArgument, "size limits must be at least 1 KiB"};
    if (l.max_queued_bytes_per_resource < l.max_value_bytes || l.max_queued_bytes < l.max_queued_bytes_per_resource)
        return Status{ErrorCode::InvalidArgument, "queue quotas must hold at least one maximum-size value, the total at least one resource's"};
    if (l.max_events_per_update == 0 || l.log_lines_per_second == 0 || l.max_call_depth == 0)
        return Status{ErrorCode::InvalidArgument, "event, log and call-depth limits must be positive"};
    if (l.error_window.count() <= 0) return Status{ErrorCode::InvalidArgument, "error_window must be positive"};
    for (const auto& [id, perms] : config.grants) {
        if (!valid_resource_id(id)) return Status{ErrorCode::InvalidArgument, "grants: invalid resource id '" + id + "'"};
        for (const auto& p : perms)
            if (!valid_name(p, 64, true)) return Status{ErrorCode::InvalidArgument, "grants: invalid permission '" + p + "'"};
    }
    for (const auto& p : config.grant_to_all)
        if (!valid_name(p, 64, true)) return Status{ErrorCode::InvalidArgument, "grant_to_all: invalid permission '" + p + "'"};
    for (const auto& [id, v] : config.config_overrides)
        if (!v.is_map()) return Status{ErrorCode::InvalidArgument, "config_overrides for '" + id + "' must be a map"};
    return std::unique_ptr<ResourceManager>(new ResourceManager(std::make_unique<Impl>(std::move(config))));
}

ResourceManager::ResourceManager(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ResourceManager::~ResourceManager() {
    impl_->observer = nullptr; // no callbacks into a host that is tearing down
    impl_->destroying = true;  // lifecycle requests from stop handlers are refused (audit A-M4)
    if (impl_->depth == 0 && !impl_->finishing) {
        impl_->begin_tick();
        impl_->do_stop_all();
    }
    impl_->deferred.clear();
    impl_->queue.clear();
    impl_->host_queue.clear();
}

Status ResourceManager::register_function(std::string name, std::string permission, NativeFunction function,
                                          std::string description) {
    if (!valid_name(name, 64, true)) return {ErrorCode::InvalidArgument, "invalid function name '" + name + "'"};
    const std::string head = name.substr(0, name.find('.'));
    if (kReservedNative.contains(head)) return {ErrorCode::InvalidArgument, "'" + head + "' is reserved by the scripting API"};
    if (!permission.empty() && !valid_name(permission, 64, true)) return {ErrorCode::InvalidArgument, "invalid permission name '" + permission + "'"};
    if (!function) return {ErrorCode::InvalidArgument, "function is empty"};
    for (const auto& [existing, n] : impl_->natives)
        if (existing == name || existing.starts_with(name + ".") || name.starts_with(existing + "."))
            return {ErrorCode::AlreadyExists, "'" + name + "' conflicts with '" + existing + "'"};
    impl_->natives.emplace(std::move(name), Impl::Native{std::move(permission), std::move(description), std::move(function)});
    return {};
}

Status ResourceManager::register_runtime(std::unique_ptr<IScriptRuntime> runtime) {
    if (!runtime) return {ErrorCode::InvalidArgument, "runtime is empty"};
    const std::string language(runtime->language());
    if (language.empty()) return {ErrorCode::InvalidArgument, "runtime has no language name"};
    if (impl_->runtimes.contains(language)) return {ErrorCode::AlreadyExists, "runtime '" + language + "' already registered"};
    impl_->runtimes.emplace(language, std::move(runtime));
    return {};
}

void ResourceManager::set_observer(IResourceObserver* observer) { impl_->observer = observer; }

std::vector<std::string> ResourceManager::discover() {
    std::error_code ec;
    if (!impl_->cfg.resources_directory.empty()) {
        impl_->diags.clear(); // the diagnostics of this scan (audit A-M3)
        std::vector<fs::path> dirs;
        fs::directory_iterator it(impl_->cfg.resources_directory, ec);
        for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            if (it->is_directory(e2) && fs::exists(it->path() / "resource.toml", e2)) dirs.push_back(it->path());
        }
        if (ec)
            impl_->diags.push_back({impl_->cfg.resources_directory, {}, {ErrorCode::IoError, "cannot scan: " + ec.message()}});
        std::sort(dirs.begin(), dirs.end());
        for (const auto& d : dirs)
            if (!impl_->known_directory(d)) (void)impl_->add(d);
    }
    std::vector<std::string> ids;
    for (const auto& [id, r] : impl_->resources) ids.push_back(id);
    return ids;
}

Status ResourceManager::add_resource(const fs::path& directory) { return impl_->add(directory); }

Status ResourceManager::remove_resource(std::string_view id) {
    // A resource must not disappear under a running script or observer (audit A-H3).
    if (impl_->depth != 0 || impl_->finishing) return {ErrorCode::InvalidState, "resources cannot be removed from inside a script call"};
    auto it = impl_->resources.find(id);
    if (it == impl_->resources.end()) return {ErrorCode::NotFound, "unknown resource '" + std::string(id) + "'"};
    const auto s = it->second->state;
    if (s != ResourceState::Stopped && s != ResourceState::Failed) return {ErrorCode::InvalidState, "stop the resource first"};
    impl_->resources.erase(it);
    return {};
}

std::vector<Diagnostic> ResourceManager::diagnostics() const { return impl_->diags; }

std::vector<Diagnostic> ResourceManager::validate() const {
    std::vector<Diagnostic> out;
    for (const auto& [id, r] : impl_->resources) {
        std::vector<std::string> order, path;
        if (Status st = const_cast<Impl&>(*impl_).resolve(id, order, path, false); !st)
            out.push_back({r->manifest.directory, id, st});
    }
    return out;
}

Status ResourceManager::start(std::string_view id) { return impl_->lifecycle(Impl::OpKind::Start, id); }
Status ResourceManager::stop(std::string_view id) { return impl_->lifecycle(Impl::OpKind::Stop, id); }
Status ResourceManager::restart(std::string_view id) { return impl_->lifecycle(Impl::OpKind::Restart, id); }

Status ResourceManager::start_all() {
    if (impl_->destroying) return {ErrorCode::InvalidState, "the resource manager is being destroyed"};
    std::vector<std::string> ids;
    for (const auto& [id, r] : impl_->resources) ids.push_back(id);
    if (impl_->depth != 0 || impl_->finishing) {
        for (const auto& id : ids) impl_->deferred.push_back({Impl::OpKind::Start, id, {}});
        return {};
    }
    impl_->begin_tick();
    Status first;
    std::set<std::string, std::less<>> failed;
    for (const auto& id : ids) {
        const Impl::Resource* r = impl_->find(id);
        if (r == nullptr || r->state == ResourceState::Started) continue;
        Status st = failed.contains(id) ? Status{ErrorCode::DependencyFailed, "'" + id + "' failed to start"} : impl_->do_start(id, &failed);
        if (first && !st) first = st;
    }
    impl_->finish();
    return first;
}

void ResourceManager::stop_all() {
    if (impl_->destroying) return;
    if (impl_->depth != 0 || impl_->finishing) {
        impl_->deferred.push_back({Impl::OpKind::StopAll, {}, {}}); // audit A-M1
        return;
    }
    impl_->begin_tick();
    impl_->do_stop_all();
    impl_->finish();
}

void ResourceManager::emit(std::string_view event, const Value& payload) {
    if (impl_->depth != 0 || impl_->finishing) {
        impl_->host_event(std::string(event), "host", payload);
        return;
    }
    impl_->begin_tick();
    std::vector<Impl::QueuedEvent> carry;
    Impl::QueuedEvent e{std::string(event), std::make_shared<Impl::Payload>(Impl::Payload{"host", payload, 0, false}), {}};
    impl_->dispatch(e, carry);
    // Listeners not reached within the budget get the event in the next update.
    impl_->host_queue.insert(impl_->host_queue.begin(), std::make_move_iterator(carry.begin()), std::make_move_iterator(carry.end()));
    impl_->finish();
}

void ResourceManager::update() {
    if (impl_->depth != 0 || impl_->finishing) return;
    impl_->begin_tick();
    impl_->run_timers();
    impl_->finish();
}

Result<Value> ResourceManager::execute_command(std::string_view name, const std::vector<std::string>& args,
                                               const CommandInvoker& invoker) {
    if (impl_->depth != 0 || impl_->finishing)
        return Status{ErrorCode::InvalidState, "commands cannot be executed from inside a script call"};
    auto it = impl_->commands.find(name);
    if (it == impl_->commands.end()) return Status{ErrorCode::NotFound, "unknown command '" + std::string(name) + "'"};
    Impl::Resource* r = impl_->find(it->second.resource);
    if (!Impl::running(r)) return Status{ErrorCode::InvalidState, "the resource providing this command is not running"};
    impl_->begin_tick();
    Value::Array words;
    for (const auto& a : args) words.emplace_back(a);
    const Value who = Value::map({{"name", invoker.name}, {"console", invoker.console}});
    const CallbackId cb = it->second.callback;
    Result<Value> result = Value();
    {
        Impl::Scope s(*impl_);
        result = Impl::invoke(*r, cb, {Value(std::move(words)), who});
    }
    if (!result) impl_->record_error(*r, "command " + std::string(name), result.error());
    impl_->finish();
    return result;
}

std::vector<ResourceInfo> ResourceManager::resources() const {
    std::vector<ResourceInfo> out;
    for (const auto& [id, r] : impl_->resources) out.push_back(impl_->info(*r));
    return out;
}

Result<ResourceInfo> ResourceManager::resource(std::string_view id) const {
    const Impl::Resource* r = impl_->find(id);
    if (r == nullptr) return Status{ErrorCode::NotFound, "unknown resource '" + std::string(id) + "'"};
    return impl_->info(*r);
}

std::vector<CommandInfo> ResourceManager::commands() const {
    std::vector<CommandInfo> out;
    for (const auto& [name, c] : impl_->commands) out.push_back({name, c.description, c.resource});
    return out;
}

std::uint64_t ResourceManager::script_memory_bytes() const {
    std::uint64_t total = 0;
    for (const auto& [id, r] : impl_->resources)
        if (r->context) total += r->context->memory_used();
    return total;
}

} // namespace msix::script
