// The Lua 5.4 runtime: one sandboxed lua_State per resource.
//
// Lua is compiled as C++ (vcpkg feature "cpp"), so Lua errors unwind with C++ exceptions
// and destructors in this file run. Every Lua API call that can allocate or raise runs
// inside lua_pcall (protected mode); the panic handler is a last resort only.
#include "msix/scripting/runtime.hpp"

#include "lua_patterns.hpp"
#include "script_clock.hpp"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace msix::script {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int kHookStep = 1000;            ///< VM instructions between limit checks.
constexpr int kMaxValueDepth = 32;
constexpr std::size_t kMaxLogBytes = 4096;
constexpr const char* kLoadedKey = "msix.loaded"; ///< Registry table of required modules.
constexpr std::size_t kMinStackHeadroom = 256 * 1024; ///< Native stack kept free for nested calls.

/// When a script call must end: in script time (script_clock.hpp), and in real time.
struct Deadline {
    std::chrono::nanoseconds used = std::chrono::nanoseconds::max();
    Clock::time_point real = Clock::time_point::max();
};
/// Deadline of the script call that is running on this thread (never, when there is none):
/// a nested call into another resource never gets more time than its caller has.
thread_local Deadline t_outer_deadline;

constexpr const char* kTimeLimit = "time limit exceeded";
constexpr const char* kRealTimeLimit = "time limit exceeded (real time: the call waited too long for the disk or the processor)";

/// Bytes left on the current thread's stack.
#if defined(_WIN32)
std::size_t stack_remaining() {
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    const auto here = reinterpret_cast<ULONG_PTR>(&low);
    return here > low ? static_cast<std::size_t>(here - low) : 0;
}
#else
std::size_t stack_remaining() {
    // The stack bounds of this thread never change: look them up once per thread.
    thread_local std::uintptr_t low = [] {
        pthread_attr_t attr;
        void* addr = nullptr;
        std::size_t size = 0;
        if (pthread_getattr_np(pthread_self(), &attr) != 0) return std::uintptr_t{0};
        pthread_attr_getstack(&attr, &addr, &size);
        pthread_attr_destroy(&attr);
        return reinterpret_cast<std::uintptr_t>(addr);
    }();
    char marker = 0;
    const auto here = reinterpret_cast<std::uintptr_t>(&marker);
    if (low == 0) return kMinStackHeadroom * 4; // unknown bounds: do not refuse calls
    return here > low ? static_cast<std::size_t>(here - low) : 0;
}
#endif

/// Error raised by our own code inside a Lua C function; converted to a Lua error.
struct ApiError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Thrown by the panic handler (an error outside any protected call: a bug).
struct LuaPanic : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class LuaContext;
LuaContext* ctx(lua_State* L) { return *static_cast<LuaContext**>(lua_getextraspace(L)); }

/// Runs `fn` and converts C++ exceptions into Lua errors. Lua's own errors (thrown as
/// lua_longjmp*) are not std::exceptions and pass through untouched.
template <class Fn>
int guarded(lua_State* L, Fn&& fn) {
    std::string message;
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        message = "out of memory";
    } catch (const std::exception& e) {
        message = e.what();
    }
    return luaL_error(L, "%s", message.c_str());
}

class LuaContext final : public IScriptContext {
public:
    LuaContext(IResourceHost& host, const ExecutionLimits& limits) : host_(host), limits_(limits) {}

    ~LuaContext() override {
        if (L_ == nullptr) return;
        if (broken_) return; // a panicked state cannot be closed safely; its memory is bounded
        // Finalizers (__gc, __close) run during lua_close: keep them under a fresh budget so
        // a hostile finalizer cannot hang the server. Errors in finalizers become warnings.
        arm(limits_.start_instructions, limits_.start_time);
        try {
            lua_close(L_);
        } catch (...) {
            // LuaPanic during close: nothing more to do.
        }
        L_ = nullptr;
    }

    Status init() {
        L_ = lua_newstate(&LuaContext::alloc, this);
        if (L_ == nullptr) return {ErrorCode::LimitExceeded, "cannot create the Lua state (memory limit too low?)"};
        *static_cast<LuaContext**>(lua_getextraspace(L_)) = this;
        lua_atpanic(L_, &LuaContext::panic);
        lua_setwarnf(L_, &LuaContext::warning, this);
        lua_sethook(L_, &LuaContext::hook, LUA_MASKCOUNT, kHookStep);
        arm(limits_.start_instructions, limits_.start_time);
        return protect([](lua_State* L) {
            ctx(L)->build_environment(L);
            return 0;
        });
    }

    Status run_scripts() override {
        arm(limits_.start_instructions, limits_.start_time);
        for (const auto& script : host_.manifest().scripts) {
            auto text = host_.read_file(script);
            if (!text) return {text.error().code(), "script '" + script + "': " + text.error().message()};
            const std::string chunk = "@" + host_.manifest().id + "/" + script;
            Status st = protect([&](lua_State* L) {
                if (luaL_loadbufferx(L, text.value().data(), text.value().size(), chunk.c_str(), "t") != LUA_OK) lua_error(L);
                lua_call(L, 0, 0);
                return 0;
            });
            if (!st) return st;
        }
        return {};
    }

    Result<Value> invoke(CallbackId callback, const Value::Array& args) override {
        const auto it = refs_.find(callback);
        if (it == refs_.end()) return Status{ErrorCode::NotFound, "unknown callback"};
        const int ref = it->second;
        Value result;
        arm(limits_.instructions_per_call, limits_.time_per_call);
        Status st = protect([&](lua_State* L) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!lua_checkstack(L, static_cast<int>(args.size()) + 8)) throw ApiError("too many arguments");
            for (const auto& a : args) push_value(L, a, 0);
            lua_call(L, static_cast<int>(args.size()), 1);
            std::size_t budget = limits_.max_value_bytes;
            result = to_value(L, -1, 0, budget);
            lua_pop(L, 1);
            return 0;
        });
        if (!st) return st;
        return result;
    }

    void release(CallbackId callback) override {
        const auto it = refs_.find(callback);
        if (it == refs_.end()) return;
        if (L_ != nullptr && !broken_) luaL_unref(L_, LUA_REGISTRYINDEX, it->second);
        refs_.erase(it);
    }

    [[nodiscard]] std::uint64_t memory_used() const override { return used_; }

    /// Charges work done in C code (pattern matching) to the current call's budget.
    void charge(lua_State* L, int steps) {
        if (trip_ == nullptr) {
            executed_ += static_cast<std::uint64_t>(steps);
            trip_ = executed_ > budget_ ? "instruction limit exceeded" : time_up();
        }
        if (trip_ != nullptr) {
            lua_sethook(L, &LuaContext::hook, LUA_MASKCOUNT, 1);
            luaL_error(L, "%s (pattern matching)", trip_);
        }
    }

private:
    // ---- memory, budgets, protected calls ----------------------------------------------

    static void* alloc(void* ud, void* ptr, std::size_t osize, std::size_t nsize) {
        auto* self = static_cast<LuaContext*>(ud);
        const std::size_t old = ptr != nullptr ? osize : 0;
        if (nsize == 0) {
            std::free(ptr);
            self->used_ -= old;
            return nullptr;
        }
        // Growth beyond the limit fails (Lua then collects garbage and retries once,
        // before raising a memory error); shrinking never fails, as Lua requires.
        if (nsize > old && self->used_ - old + nsize > self->limits_.memory_bytes) return nullptr;
        void* p = std::realloc(ptr, nsize);
        if (p == nullptr) return nullptr;
        self->used_ = self->used_ - old + nsize;
        return p;
    }

    void arm(std::uint64_t instructions, std::chrono::milliseconds time) {
        budget_ = instructions;
        executed_ = 0;
        // A call nested inside another script's call (an export) gets at most the
        // caller's remaining time, so a loop of export calls cannot multiply the time
        // limit (audit S-C4).
        const auto now = Clock::now();
        const auto used = detail::script_time();
        deadline_.used = std::min(used + std::chrono::nanoseconds(time), t_outer_deadline.used);
        deadline_.real = std::min(now + detail::real_time_ceiling(time), t_outer_deadline.real);
        next_look_ = std::min(now + std::chrono::duration_cast<Clock::duration>(deadline_.used - used), deadline_.real);
        trip_ = nullptr;
        if (L_ != nullptr) lua_sethook(L_, &LuaContext::hook, LUA_MASKCOUNT, kHookStep);
    }

    /// The time limit this call has reached, or nullptr. Script time never runs faster than
    /// real time, so the processor clock (a system call) is read only once as much real time
    /// has passed as the call had script time left.
    const char* time_up() {
        const auto now = Clock::now();
        if (now <= next_look_) return nullptr;
        const auto used = detail::script_time();
        if (used > deadline_.used) return kTimeLimit;
        if (now > deadline_.real) return kRealTimeLimit;
        next_look_ = std::min(now + std::chrono::duration_cast<Clock::duration>(deadline_.used - used), deadline_.real);
        return nullptr;
    }

    /// Count hook: enforces the instruction budget and the time limits. Once a
    /// limit is reached the hook fires on every instruction of every thread, so the error
    /// cannot be swallowed by pcall loops or coroutines: each frame that resumes Lua code
    /// immediately raises again, until control returns to the host.
    static void hook(lua_State* L, lua_Debug*) {
        LuaContext* self = ctx(L);
        if (self->trip_ == nullptr) {
            self->executed_ += kHookStep;
            self->trip_ = self->executed_ > self->budget_ ? "instruction limit exceeded" : self->time_up();
        }
        if (self->trip_ != nullptr) {
            if (lua_gethookcount(L) != 1) lua_sethook(L, &LuaContext::hook, LUA_MASKCOUNT, 1);
            luaL_error(L, "%s", self->trip_);
        }
        if (lua_gethookcount(L) != kHookStep) lua_sethook(L, &LuaContext::hook, LUA_MASKCOUNT, kHookStep);
    }

    static int panic(lua_State* L) {
        LuaContext* self = ctx(L);
        self->broken_ = true;
        const char* msg = lua_tostring(L, -1);
        throw LuaPanic(msg != nullptr ? msg : "Lua panic");
    }

    static void warning(void* ud, const char* msg, int tocont) {
        auto* self = static_cast<LuaContext*>(ud);
        self->warning_ += msg;
        if (tocont == 0) {
            if (!self->warning_.empty() && self->warning_.front() != '@') // '@' = Lua control messages
                self->host_.log(LogLevel::Warning, "lua: " + self->warning_);
            self->warning_.clear();
        }
    }

    static int traceback(lua_State* L) {
        const char* msg = lua_tostring(L, 1);
        if (msg == nullptr) msg = luaL_typename(L, 1);
        luaL_traceback(L, L, msg, 1);
        return 1;
    }

    /// Runs `body(L)` in protected mode with a traceback. Returns ScriptError /
    /// LimitExceeded on failure. Never throws.
    template <class Body>
    Status protect(Body&& body) {
        if (broken_) return {ErrorCode::InvalidState, "script instance is unusable after an internal error"};
        if (in_call_) return {ErrorCode::InvalidState, "re-entrant call into a running script"};
        // Nested calls across resources each add Lua's own C stack usage (up to 200 levels
        // per state); refuse before the native thread stack runs out (audit S-M3).
        if (stack_remaining() < kMinStackHeadroom)
            return {ErrorCode::LimitExceeded, "stack exhausted by nested calls between resources"};
        in_call_ = true;
        const Deadline saved_outer = t_outer_deadline;
        t_outer_deadline = deadline_;
        struct RestoreOuter {
            Deadline value;
            ~RestoreOuter() { t_outer_deadline = value; }
        } restore_outer{saved_outer};
        struct Thunk {
            Body* body;
            static int run(lua_State* L) {
                auto* t = static_cast<Thunk*>(lua_touserdata(L, 1));
                lua_settop(L, 0);
                return guarded(L, [&] { return (*t->body)(L); });
            }
        } thunk{&body};
        int status = LUA_OK;
        std::string message;
        try {
            const int base = lua_gettop(L_);
            lua_pushcfunction(L_, &LuaContext::traceback);
            lua_pushcfunction(L_, &Thunk::run);
            lua_pushlightuserdata(L_, &thunk);
            status = lua_pcall(L_, 1, 0, base + 1);
            if (status != LUA_OK) {
                const char* m = lua_tostring(L_, -1);
                message = m != nullptr ? m : "error object is not a string";
            }
            lua_settop(L_, base);
        } catch (const LuaPanic& e) {
            in_call_ = false;
            return {ErrorCode::ScriptError, std::string("internal Lua error: ") + e.what()};
        }
        in_call_ = false;
        // The budget itself carries over (several scripts share the start budget); only
        // the tripped state is cleared so the next protected call starts normally.
        const char* trip = trip_;
        trip_ = nullptr;
        lua_sethook(L_, &LuaContext::hook, LUA_MASKCOUNT, kHookStep);
        if (status == LUA_OK) return {};
        if (trip != nullptr) {
            if (message.find(trip) == std::string::npos) message = std::string(trip) + ": " + message;
            return {ErrorCode::LimitExceeded, message};
        }
        if (status == LUA_ERRMEM)
            return {ErrorCode::LimitExceeded, "memory limit exceeded (" + std::to_string(limits_.memory_bytes) + " bytes)"};
        return {ErrorCode::ScriptError, message};
    }

    // ---- values --------------------------------------------------------------------------

    static void push_value(lua_State* L, const Value& v, int depth) {
        if (depth > kMaxValueDepth) throw ApiError("value nested too deeply");
        if (!lua_checkstack(L, 4)) throw ApiError("Lua stack exhausted");
        switch (v.kind()) {
        case Value::Kind::Nil: lua_pushnil(L); break;
        case Value::Kind::Bool: lua_pushboolean(L, v.as_bool() ? 1 : 0); break;
        case Value::Kind::Int: lua_pushinteger(L, static_cast<lua_Integer>(v.as_int())); break;
        case Value::Kind::Number: lua_pushnumber(L, v.as_number()); break;
        case Value::Kind::String: lua_pushlstring(L, v.as_string().data(), v.as_string().size()); break;
        case Value::Kind::Array: {
            const auto& a = v.as_array();
            lua_createtable(L, static_cast<int>(a.size()), 0);
            for (std::size_t i = 0; i < a.size(); ++i) {
                push_value(L, a[i], depth + 1);
                lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
            }
            break;
        }
        case Value::Kind::Map: {
            const auto& m = v.as_map();
            lua_createtable(L, 0, static_cast<int>(m.size()));
            for (const auto& e : m) {
                lua_pushlstring(L, e.key.data(), e.key.size());
                push_value(L, e.value, depth + 1);
                lua_rawset(L, -3);
            }
            break;
        }
        }
    }

    /// Converts the Lua value at `idx` (plain data only) to a Value. `budget` bounds the
    /// total size (strings plus 16 bytes per element); tables nested deeper than 32
    /// levels, including cycles, are refused.
    static Value to_value(lua_State* L, int idx, int depth, std::size_t& budget) {
        idx = lua_absindex(L, idx);
        auto charge = [&](std::size_t n) {
            if (n > budget) throw ApiError("value too large");
            budget -= n;
        };
        charge(16);
        switch (lua_type(L, idx)) {
        case LUA_TNIL: return Value();
        case LUA_TBOOLEAN: return Value(lua_toboolean(L, idx) != 0);
        case LUA_TNUMBER:
            if (lua_isinteger(L, idx)) return Value(static_cast<std::int64_t>(lua_tointeger(L, idx)));
            return Value(static_cast<double>(lua_tonumber(L, idx)));
        case LUA_TSTRING: {
            std::size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);
            charge(len);
            return Value(std::string(s, len));
        }
        case LUA_TTABLE: {
            if (depth >= kMaxValueDepth) throw ApiError("table nested too deeply (or cyclic)");
            if (!lua_checkstack(L, 4)) throw ApiError("Lua stack exhausted");
            // A sequence 1..n becomes an array; a table with only string keys a map.
            std::size_t count = 0;
            bool all_int = true, all_str = true;
            lua_Integer max_key = 0;
            lua_pushnil(L);
            while (lua_next(L, idx) != 0) {
                ++count;
                if (lua_type(L, -2) == LUA_TNUMBER && lua_isinteger(L, -2)) {
                    all_str = false;
                    const lua_Integer k = lua_tointeger(L, -2);
                    if (k < 1) all_int = false;
                    else if (k > max_key) max_key = k;
                } else if (lua_type(L, -2) == LUA_TSTRING) {
                    all_int = false;
                } else {
                    all_int = all_str = false;
                }
                lua_pop(L, 1);
            }
            if (count == 0) return Value(Value::Map{});
            if (all_int && static_cast<std::size_t>(max_key) == count) {
                Value::Array out;
                charge(count * 16); // before reserving: the budget bounds C++ memory too (audit S-L4)
                out.reserve(count);
                for (lua_Integer i = 1; i <= max_key; ++i) {
                    lua_rawgeti(L, idx, i);
                    out.push_back(to_value(L, -1, depth + 1, budget));
                    lua_pop(L, 1);
                }
                return Value(std::move(out));
            }
            if (!all_str) throw ApiError("table keys must be all strings, or the sequence 1..n");
            Value out{Value::Map{}};
            lua_pushnil(L);
            while (lua_next(L, idx) != 0) {
                std::size_t len = 0;
                const char* k = lua_tolstring(L, -2, &len); // string keys only: no conversion side effects
                charge(len);
                // Lua table keys are unique already: append, no lookup (quadratic before; S-C4).
                Value v = to_value(L, -1, depth + 1, budget);
                out.map_ref().push_back(MapEntry{std::string(k, len), std::move(v)});
                lua_pop(L, 1);
            }
            return out;
        }
        default:
            throw ApiError(std::string("cannot pass a ") + luaL_typename(L, idx) + " (only nil, booleans, numbers, "
                                                                                  "strings and tables of them)");
        }
    }

    static Value::Array args_to_values(lua_State* L, int first, std::size_t max_bytes) {
        Value::Array out;
        std::size_t budget = max_bytes;
        const int top = lua_gettop(L);
        for (int i = first; i <= top; ++i) out.push_back(to_value(L, i, 0, budget));
        return out;
    }

    CallbackId retain(lua_State* L, int idx) {
        luaL_checktype(L, idx, LUA_TFUNCTION);
        lua_pushvalue(L, idx);
        const int ref = luaL_ref(L, LUA_REGISTRYINDEX);
        const CallbackId id = next_callback_++;
        refs_.emplace(id, ref);
        return id;
    }

    static void fail(const Status& st) { throw ApiError(st.message()); }

    // ---- environment -----------------------------------------------------------------------

    void build_environment(lua_State* L) {
        // Only side-effect-free standard libraries; no io, package, debug.
        static const luaL_Reg libs[] = {{LUA_GNAME, luaopen_base},       {LUA_TABLIBNAME, luaopen_table},
                                        {LUA_STRLIBNAME, luaopen_string}, {LUA_MATHLIBNAME, luaopen_math},
                                        {LUA_UTF8LIBNAME, luaopen_utf8},  {LUA_COLIBNAME, luaopen_coroutine},
                                        {LUA_OSLIBNAME, luaopen_os}};
        for (const auto& lib : libs) {
            luaL_requiref(L, lib.name, lib.func, 1);
            lua_pop(L, 1);
        }
        // Remove everything that reaches the file system, processes or bytecode.
        const auto remove = [L](const char* table, const char* field) {
            if (table == nullptr) {
                lua_pushnil(L);
                lua_setglobal(L, field);
                return;
            }
            lua_getglobal(L, table);
            lua_pushnil(L);
            lua_setfield(L, -2, field);
            lua_pop(L, 1);
        };
        for (const char* f : {"dofile", "loadfile", "warn", "require"}) remove(nullptr, f);
        remove(LUA_STRLIBNAME, "dump");
        for (const char* f : {"execute", "exit", "getenv", "remove", "rename", "setlocale", "tmpname"})
            remove(LUA_OSLIBNAME, f);
        lua_register(L, "load", &LuaContext::api_load);
        lua_register(L, "collectgarbage", &LuaContext::api_collectgarbage);
        lua_register(L, "print", &LuaContext::api_print);
        lua_register(L, "require", &LuaContext::api_require);
        lua_newtable(L);
        lua_setfield(L, LUA_REGISTRYINDEX, kLoadedKey);
        // Pattern matching runs in C, where count hooks never fire: use the copy that
        // charges the instruction budget (lua_patterns.cpp).
        lua_getglobal(L, LUA_STRLIBNAME);
        static const luaL_Reg patterns[] = {{"find", msix_str_find},
                                            {"match", msix_str_match},
                                            {"gmatch", msix_gmatch},
                                            {"gsub", msix_str_gsub},
                                            {nullptr, nullptr}};
        luaL_setfuncs(L, patterns, 0);
        lua_pop(L, 1);
        // Code that Lua runs with hooks disabled could never be interrupted:
        //  * xpcall message handlers: xpcall calls its handler after unwinding instead;
        //  * __gc finalizers, and __close handlers of a coroutine killed by a limit error
        //    (Lua does not re-enable hooks on such a thread; audit S-C1): metatables with
        //    __gc or __close are refused, and the shared string metatable is locked so it
        //    cannot be given one.
        // C library loops that never reach a hook (audit S-C2) are replaced by Lua code:
        // table.move, table.insert, table.remove; string.rep of an empty result.
        static const char prelude[] =
            "local pcall, error, type, rawget, select, pack, unpack, setmt, tointeger, maxint, srep, tostr = "
            "  pcall, error, type, rawget, select, table.pack, table.unpack, setmetatable, math.tointeger,"
            "  math.maxinteger, string.rep, tostring\n"
            "getmetatable('').__metatable = false\n"
            "function xpcall(f, handler, ...)\n"
            "  local r = pack(pcall(f, ...))\n"
            "  if r[1] then return unpack(r, 1, r.n) end\n"
            "  return false, handler(r[2])\n"
            "end\n"
            "function setmetatable(t, mt)\n"
            "  if type(mt) == 'table' and (rawget(mt, '__gc') ~= nil or rawget(mt, '__close') ~= nil) then\n"
            "    error('__gc and __close metamethods are not available to resources', 2)\n"
            "  end\n"
            "  return setmt(t, mt)\n"
            "end\n"
            "local function int(v, n, fname)\n"
            "  local i = tointeger(v)\n"
            "  if i == nil then error(('bad argument #%d to \\'%s\\' (number has no integer representation)'):format(n, fname), 3) end\n"
            "  return i\n"
            "end\n"
            "function string.rep(s, n, sep)\n"
            "  if #tostr(s) == 0 and (sep == nil or #tostr(sep) == 0) then int(n, 2, 'rep') return '' end\n"
            "  return srep(s, n, sep)\n"
            "end\n"
            "function table.insert(t, ...)\n"
            "  local n = select('#', ...)\n"
            "  local e = #t + 1\n"
            "  if n == 1 then t[e] = ... return end\n"
            "  if n ~= 2 then error(\"wrong number of arguments to 'insert'\", 2) end\n"
            "  local pos, v = ...\n"
            "  pos = int(pos, 2, 'insert')\n"
            "  if pos < 1 or pos > e then error(\"bad argument #2 to 'insert' (position out of bounds)\", 2) end\n"
            "  for i = e, pos + 1, -1 do t[i] = t[i - 1] end\n"
            "  t[pos] = v\n"
            "end\n"
            "function table.remove(t, pos)\n"
            "  local size = #t\n"
            "  if pos == nil then pos = size else\n"
            "    pos = int(pos, 2, 'remove')\n"
            "    if pos ~= size and (pos < 1 or pos > size + 1) then\n"
            "      error(\"bad argument #2 to 'remove' (position out of bounds)\", 2)\n"
            "    end\n"
            "  end\n"
            "  local v = t[pos]\n"
            "  while pos < size do t[pos] = t[pos + 1] pos = pos + 1 end\n"
            "  t[pos] = nil\n"
            "  return v\n"
            "end\n"
            "function table.move(a1, f, e, t, a2)\n"
            "  if a2 == nil then a2 = a1 end\n"
            "  f, e, t = int(f, 2, 'move'), int(e, 3, 'move'), int(t, 4, 'move')\n"
            "  if e >= f then\n"
            "    if not (f > 0 or e < maxint + f) then error(\"bad argument #3 to 'move' (too many elements to move)\", 2) end\n"
            "    local n = e - f\n"
            "    if t > maxint - n then error(\"bad argument #4 to 'move' (destination wrap around)\", 2) end\n"
            "    if t > e or t <= f or a2 ~= a1 then\n"
            "      for i = 0, n do a2[t + i] = a1[f + i] end\n"
            "    else\n"
            "      for i = n, 0, -1 do a2[t + i] = a1[f + i] end\n"
            "    end\n"
            "  end\n"
            "  return a2\n"
            "end\n";
        if (luaL_loadbufferx(L, prelude, sizeof(prelude) - 1, "=msix prelude", "t") != LUA_OK) lua_error(L);
        lua_call(L, 0, 0);

        // The msix table.
        lua_newtable(L);
        const IResourceHost& host = host_;
        lua_createtable(L, 0, 4);
        lua_pushstring(L, host.manifest().id.c_str());
        lua_setfield(L, -2, "id");
        lua_pushstring(L, host.manifest().name.c_str());
        lua_setfield(L, -2, "name");
        lua_pushstring(L, host.manifest().version.to_string().c_str());
        lua_setfield(L, -2, "version");
        lua_pushstring(L, reinterpret_cast<const char*>(host.manifest().directory.filename().u8string().c_str()));
        lua_setfield(L, -2, "folder");
        lua_setfield(L, -2, "resource");

        static const luaL_Reg log_fns[] = {{"debug", &LuaContext::api_log<LogLevel::Debug>},
                                           {"info", &LuaContext::api_log<LogLevel::Info>},
                                           {"warn", &LuaContext::api_log<LogLevel::Warning>},
                                           {"error", &LuaContext::api_log<LogLevel::Error>},
                                           {nullptr, nullptr}};
        luaL_newlib(L, log_fns);
        lua_setfield(L, -2, "log");
        static const luaL_Reg top_fns[] = {{"on", &LuaContext::api_on},
                                           {"off", &LuaContext::api_off},
                                           {"emit", &LuaContext::api_emit},
                                           {"has_permission", &LuaContext::api_has_permission},
                                           {nullptr, nullptr}};
        luaL_setfuncs(L, top_fns, 0);
        static const luaL_Reg timer_fns[] = {{"after", &LuaContext::api_timer<false>},
                                             {"every", &LuaContext::api_timer<true>},
                                             {"cancel", &LuaContext::api_timer_cancel},
                                             {nullptr, nullptr}};
        luaL_newlib(L, timer_fns);
        lua_setfield(L, -2, "timer");
        static const luaL_Reg command_fns[] = {{"register", &LuaContext::api_command_register}, {nullptr, nullptr}};
        luaL_newlib(L, command_fns);
        lua_setfield(L, -2, "commands");
        static const luaL_Reg export_fns[] = {{"define", &LuaContext::api_export_define}, {nullptr, nullptr}};
        luaL_newlib(L, export_fns);
        lua_setfield(L, -2, "exports");
        static const luaL_Reg resource_fns[] = {{"call", &LuaContext::api_resource_call}, {nullptr, nullptr}};
        luaL_newlib(L, resource_fns);
        lua_setfield(L, -2, "resources");
        static const luaL_Reg file_fns[] = {{"read", &LuaContext::api_file_read}, {nullptr, nullptr}};
        luaL_newlib(L, file_fns);
        lua_setfield(L, -2, "files");
        push_value(L, host.config(), 0);
        lua_setfield(L, -2, "config");

        // Native functions: "players.list" -> msix.players.list.
        for (const auto& name : host.native_functions()) {
            int depth = 0;
            std::size_t start = 0;
            lua_pushvalue(L, -1); // msix table
            while (true) {
                const auto dot = name.find('.', start);
                const std::string part = name.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
                if (dot == std::string::npos) {
                    lua_pushstring(L, name.c_str());
                    lua_pushcclosure(L, &LuaContext::api_native, 1);
                    lua_setfield(L, -2, part.c_str());
                    break;
                }
                if (lua_getfield(L, -1, part.c_str()) != LUA_TTABLE) {
                    lua_pop(L, 1);
                    lua_newtable(L);
                    lua_pushvalue(L, -1);
                    lua_setfield(L, -3, part.c_str());
                }
                lua_remove(L, -2);
                ++depth;
                start = dot + 1;
            }
            lua_pop(L, 1);
        }
        lua_setglobal(L, "msix");
    }

    // ---- Lua-facing functions ----------------------------------------------------------------

    static std::string concat_args(lua_State* L, int first) {
        std::string out;
        const int top = lua_gettop(L);
        for (int i = first; i <= top; ++i) {
            if (i > first) out += '\t';
            std::size_t len = 0;
            const char* s = luaL_tolstring(L, i, &len); // honours __tostring (runs under the budget)
            out.append(s, std::min(len, kMaxLogBytes));
            lua_pop(L, 1);
            if (out.size() >= kMaxLogBytes) {
                out.resize(kMaxLogBytes);
                out += " [truncated]";
                break;
            }
        }
        return out;
    }

    template <LogLevel Level>
    static int api_log(lua_State* L) {
        return guarded(L, [&] {
            ctx(L)->host_.log(Level, concat_args(L, 1));
            return 0;
        });
    }

    static int api_print(lua_State* L) { return api_log<LogLevel::Info>(L); }

    static int api_on(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const char* event = luaL_checkstring(L, 1);
            const CallbackId cb = self->retain(L, 2);
            auto id = self->host_.add_listener(event, cb);
            if (!id) {
                self->release(cb);
                fail(id.error());
            }
            lua_pushinteger(L, static_cast<lua_Integer>(id.value()));
            return 1;
        });
    }

    static int api_off(lua_State* L) {
        return guarded(L, [&] {
            const auto id = static_cast<std::uint64_t>(luaL_checkinteger(L, 1));
            lua_pushboolean(L, ctx(L)->host_.remove_listener(id).ok() ? 1 : 0);
            return 1;
        });
    }

    static int api_emit(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const char* event = luaL_checkstring(L, 1);
            std::size_t budget = self->limits_.max_value_bytes;
            Value payload = lua_gettop(L) >= 2 ? to_value(L, 2, 0, budget) : Value();
            if (Status st = self->host_.emit(event, std::move(payload)); !st) fail(st);
            return 0;
        });
    }

    static int api_has_permission(lua_State* L) {
        return guarded(L, [&] {
            lua_pushboolean(L, ctx(L)->host_.has_permission(luaL_checkstring(L, 1)) ? 1 : 0);
            return 1;
        });
    }

    template <bool Repeat>
    static int api_timer(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const lua_Integer ms = luaL_checkinteger(L, 1);
            if (ms < 0) throw ApiError("timer delay must not be negative");
            const CallbackId cb = self->retain(L, 2);
            auto id = self->host_.add_timer(cb, std::chrono::milliseconds(ms), Repeat);
            if (!id) {
                self->release(cb);
                fail(id.error());
            }
            lua_pushinteger(L, static_cast<lua_Integer>(id.value()));
            return 1;
        });
    }

    static int api_timer_cancel(lua_State* L) {
        return guarded(L, [&] {
            const auto id = static_cast<std::uint64_t>(luaL_checkinteger(L, 1));
            lua_pushboolean(L, ctx(L)->host_.cancel_timer(id).ok() ? 1 : 0);
            return 1;
        });
    }

    static int api_command_register(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const char* name = luaL_checkstring(L, 1);
            const char* description = luaL_optstring(L, 2, "");
            const CallbackId cb = self->retain(L, 3);
            if (Status st = self->host_.register_command(name, description, cb); !st) {
                self->release(cb);
                fail(st);
            }
            return 0;
        });
    }

    static int api_export_define(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const char* name = luaL_checkstring(L, 1);
            // Optional third argument { allow = { "resource.id", ... } } restricts callers
            // (audit S-M2). Without it, any resource that depends on this one may call.
            std::vector<std::string> allow;
            bool restricted = false;
            if (!lua_isnoneornil(L, 3)) {
                luaL_checktype(L, 3, LUA_TTABLE);
                if (lua_getfield(L, 3, "allow") == LUA_TTABLE) {
                    restricted = true;
                    const lua_Integer n = luaL_len(L, -1);
                    if (n > 256) throw ApiError("allow list longer than 256");
                    for (lua_Integer i = 1; i <= n; ++i) {
                        lua_rawgeti(L, -1, i);
                        if (lua_type(L, -1) != LUA_TSTRING) throw ApiError("allow list must contain resource ids");
                        allow.emplace_back(lua_tostring(L, -1));
                        lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);
            }
            const CallbackId cb = self->retain(L, 2);
            if (Status st = self->host_.define_export(name, cb, restricted ? &allow : nullptr); !st) {
                self->release(cb);
                fail(st);
            }
            return 0;
        });
    }

    static int api_resource_call(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const std::string resource = luaL_checkstring(L, 1);
            const std::string name = luaL_checkstring(L, 2);
            Value::Array args = args_to_values(L, 3, self->limits_.max_value_bytes);
            auto r = self->host_.call_export(resource, name, std::move(args));
            self->charge(L, 0); // the caller's own deadline still applies (audit S-C4)
            if (!r) fail(r.error());
            push_value(L, r.value(), 0);
            return 1;
        });
    }

    static int api_native(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const std::string name = lua_tostring(L, lua_upvalueindex(1));
            Value::Array args = args_to_values(L, 1, self->limits_.max_value_bytes);
            auto r = [&] {
                const detail::HostCall waiting;
                return self->host_.call_native(name, std::move(args));
            }();
            self->charge(L, 0);
            if (!r) fail(r.error());
            push_value(L, r.value(), 0);
            return 1;
        });
    }

    static int api_file_read(lua_State* L) {
        return guarded(L, [&] {
            const std::string path = luaL_checkstring(L, 1);
            auto r = [&] {
                const detail::HostCall waiting;
                return ctx(L)->host_.read_file(path);
            }();
            if (!r) fail(r.error());
            lua_pushlstring(L, r.value().data(), r.value().size());
            return 1;
        });
    }

    /// load(text [, chunkname [, mode [, env]]]) restricted to source text: binary chunks
    /// (which can crash the VM) are refused whatever `mode` says.
    static int api_load(lua_State* L) {
        std::size_t len = 0;
        const char* text = luaL_checklstring(L, 1, &len);
        const char* name = luaL_optstring(L, 2, "=(load)");
        const bool has_env = !lua_isnone(L, 4);
        const int status = luaL_loadbufferx(L, text, len, name, "t");
        if (status != LUA_OK) {
            luaL_pushfail(L);
            lua_insert(L, -2);
            return 2;
        }
        if (has_env) {
            lua_pushvalue(L, 4);
            if (lua_setupvalue(L, -2, 1) == nullptr) lua_pop(L, 1);
        }
        return 1;
    }

    static int api_collectgarbage(lua_State* L) {
        static const char* const allowed[] = {"collect", "count", "step", "isrunning", nullptr};
        const int opt = luaL_checkoption(L, 1, "collect", allowed);
        switch (opt) {
        case 0: lua_gc(L, LUA_GCCOLLECT); lua_pushinteger(L, 0); return 1;
        case 1: {
            const int kb = lua_gc(L, LUA_GCCOUNT);
            const int b = lua_gc(L, LUA_GCCOUNTB);
            lua_pushnumber(L, static_cast<lua_Number>(kb) + static_cast<lua_Number>(b) / 1024.0);
            return 1;
        }
        case 2: lua_pushboolean(L, lua_gc(L, LUA_GCSTEP, static_cast<int>(luaL_optinteger(L, 2, 0)))); return 1;
        default: lua_pushboolean(L, lua_gc(L, LUA_GCISRUNNING)); return 1;
        }
    }

    /// require("a.b") loads a/b.lua from the resource directory (source only, once).
    static int api_require(lua_State* L) {
        return guarded(L, [&] {
            LuaContext* self = ctx(L);
            const std::string name = luaL_checkstring(L, 1);
            if (name.empty() || name.size() > 64) throw ApiError("invalid module name");
            std::string path;
            for (char c : name) {
                if (c == '.') path += '/';
                else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') path += c;
                else throw ApiError("invalid module name '" + name + "'");
            }
            path += ".lua";
            lua_getfield(L, LUA_REGISTRYINDEX, kLoadedKey);
            const int cached = lua_getfield(L, -1, name.c_str());
            // false marks a module that is still loading: a require cycle (audit S-L4).
            if (cached == LUA_TBOOLEAN && !lua_toboolean(L, -1)) throw ApiError("recursive require of '" + name + "'");
            if (cached != LUA_TNIL) return 1;
            lua_pop(L, 1);
            lua_pushboolean(L, 0);
            lua_setfield(L, -2, name.c_str());
            auto text = self->host_.read_file(path);
            if (!text) throw ApiError("module '" + name + "': " + text.error().message());
            const std::string chunk = "@" + self->host_.manifest().id + "/" + path;
            if (luaL_loadbufferx(L, text.value().data(), text.value().size(), chunk.c_str(), "t") != LUA_OK) lua_error(L);
            lua_pushstring(L, name.c_str());
            if (lua_pcall(L, 1, 1, 0) != LUA_OK) { // clear the loading mark, then re-raise
                lua_pushnil(L);
                lua_setfield(L, -3, name.c_str());
                lua_error(L);
            }
            if (lua_isnil(L, -1)) {
                lua_pop(L, 1);
                lua_pushboolean(L, 1);
            }
            lua_pushvalue(L, -1);
            lua_setfield(L, -3, name.c_str());
            return 1;
        });
    }

    IResourceHost& host_;
    ExecutionLimits limits_;
    lua_State* L_ = nullptr;
    std::uint64_t used_ = 0;
    std::uint64_t budget_ = 0, executed_ = 0;
    Deadline deadline_{};
    Clock::time_point next_look_{}; ///< Real time before which no time limit can be reached.
    const char* trip_ = nullptr;
    bool in_call_ = false;
    bool broken_ = false;
    std::string warning_;
    std::unordered_map<CallbackId, int> refs_;
    CallbackId next_callback_ = 1;
};

class LuaRuntime final : public IScriptRuntime {
public:
    [[nodiscard]] std::string_view language() const override { return "lua"; }
    Result<std::unique_ptr<IScriptContext>> create_context(IResourceHost& host, const ExecutionLimits& limits) override {
        auto c = std::make_unique<LuaContext>(host, limits);
        if (Status st = c->init(); !st) return st;
        return std::unique_ptr<IScriptContext>(std::move(c));
    }
};

} // namespace

std::unique_ptr<IScriptRuntime> create_lua_runtime() { return std::make_unique<LuaRuntime>(); }

} // namespace msix::script

namespace msix::script::detail {
void charge_pattern_steps(lua_State* L, int steps) { ctx(L)->charge(L, steps); }
} // namespace msix::script::detail
