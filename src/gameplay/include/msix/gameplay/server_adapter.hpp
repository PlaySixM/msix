// Administrative commands for the gameplay services in the MSix server management framework
// (msix_server). Header-only: include it only in a program that links msix::gameplay and
// msix::server; neither library depends on the other.
//
//   msix::gameplay::ServerCommandOptions opts;
//   opts.backup_directory = "backups";
//   msix::gameplay::register_server_commands(*server, *services, opts);
//
// Commands (permissions are ordinary msix_server permissions; grant them to roles):
//   gameplay status                                  gameplay.read
//   gameplay balance <character_id> <currency>      gameplay.read
//   gameplay grant <character_id> <currency> <amount> [reason]   gameplay.economy.admin
//   gameplay backup <file-name>                      gameplay.backup
//   gameplay sessions                                gameplay.read (when a coordinator is given)
//
// Sessions: ServerAdmission makes the coordinator apply the server's admission policy
// (bans, allowlist, maintenance, password, capacity); CoordinatorSessionProvider lets the
// server list, count and kick coordinator sessions (ServerOptions::sessions).
//
// Commands run on the thread that calls ServerManager::execute or update (the owner thread)
// and wait for the database (at most its request timeout).
#pragma once

#include "msix/gameplay/services.hpp"
#include "msix/gameplay/session.hpp"
#include "msix/server/scripting_adapter.hpp"
#include "msix/server/server.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace msix::gameplay {

struct ServerCommandOptions {
    /// Folder for "gameplay backup"; backups can only be written there. Empty: no backup command.
    std::filesystem::path backup_directory;
    /// Largest amount "gameplay grant" accepts (minor units).
    std::int64_t max_grant = 1'000'000'00;
    /// Adds "gameplay sessions" when set.
    SessionCoordinator* sessions = nullptr;
};

/// The server's admission policy for the session coordinator. Create it after the
/// ServerManager; the server must be Running for admit() to allow anyone.
class ServerAdmission final : public IAdmissionPolicy {
public:
    explicit ServerAdmission(server::ServerManager& server) : s_(server) {}
    Decision admit(const AuthenticatedIdentity& identity, std::string_view address, std::string_view password) override {
        server::JoinRequest r{identity.id(), identity.display_name, std::string(address), std::string(password)};
        const auto d = s_.admit(r);
        return {d.allowed, d.reason};
    }

private:
    server::ServerManager& s_;
};

/// Coordinator sessions as the server's ISessionProvider: "players" lists them, "kick"
/// ends them, and admission counts them for capacity. Messages go to `send` (optional).
class CoordinatorSessionProvider final : public server::ISessionProvider {
public:
    using SendFn = std::function<server::Status(std::string_view session_id, std::string_view text)>;
    CoordinatorSessionProvider(SessionCoordinator& sessions, SendFn send = {}) : c_(sessions), send_(std::move(send)) {}
    std::vector<server::SessionInfo> sessions() override {
        std::vector<server::SessionInfo> out;
        const std::string admitting = c_.admitting_account();  // a player reconnecting does not take their own slot
        for (const auto& i : c_.sessions()) {
            if (!admitting.empty() && i.account_id == admitting) continue;
            server::SessionInfo s;
            s.session_id = i.session_id;
            s.identity = i.identity;
            s.name = i.display_name;
            s.connected_at = std::chrono::system_clock::time_point(std::chrono::milliseconds(i.connected_at));
            out.push_back(std::move(s));
        }
        return out;
    }
    server::Status disconnect(std::string_view session_id, std::string_view reason) override {
        const auto st = c_.kick(session_id, reason);
        if (!st) return {server::ErrorCode::NotFound, st.message()};
        return {};
    }
    server::Status send_message(std::string_view session_id, std::string_view text) override {
        if (!send_) return {server::ErrorCode::Unavailable, "this server cannot send messages to players"};
        return send_(session_id, text);
    }

private:
    SessionCoordinator& c_;
    SendFn send_;
};

namespace server_perm {
inline constexpr std::string_view kRead = "gameplay.read";
inline constexpr std::string_view kEconomyAdmin = "gameplay.economy.admin";
inline constexpr std::string_view kBackup = "gameplay.backup";
} // namespace server_perm

namespace detail_server {
inline server::CommandResult fail(const script::Status& st) {
    return server::CommandResult::failure(server::from_script_status(st).code(), st.message());
}
/// A backup file name: 1-64 letters, digits, '.', '_' or '-', not starting with '.'.
inline bool valid_backup_name(const std::string& n) {
    if (n.empty() || n.size() > 64 || n.front() == '.') return false;
    for (const char c : n)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    return true;
}
} // namespace detail_server

/// The commands as specifications and handlers, for registration (or tests). The services
/// must outlive the server's use of the handlers.
inline std::vector<std::pair<server::CommandSpec, server::CommandHandler>> server_commands(GameplayServices& services,
                                                                                          ServerCommandOptions options = {}) {
    using server::ArgSpec;
    using server::ArgType;
    using server::CommandArgs;
    using server::CommandResult;
    using server::CommandSpec;
    using server::Invoker;
    using server::Json;
    std::vector<std::pair<CommandSpec, server::CommandHandler>> out;
    GameplayServices* s = &services;

    out.emplace_back(CommandSpec{"gameplay status", "Gameplay services, schema versions and database counters", std::string(server_perm::kRead), {}},
                     [s](const Invoker&, const CommandArgs&) {
                         std::string text = "modules:";
                         server::JsonObject modules;
                         for (const auto& [module, migrations] : GameplayServices::migrations()) {
                             auto v = s->database().schema_version(module);
                             const std::int64_t version = v ? v.value() : -1;
                             text += " " + module + "=" + std::to_string(version);
                             modules.emplace_back(module, Json(version));
                         }
                         const auto st = s->database().stats();
                         text += "; requests completed " + std::to_string(st.completed) + ", failed " + std::to_string(st.failed) +
                                 ", rejected " + std::to_string(st.rejected) + ", timed out " + std::to_string(st.timed_out) +
                                 ", pending " + std::to_string(st.pending);
                         return CommandResult::success(
                             text, Json::object({{"schema_versions", Json(std::move(modules))},
                                                 {"economy", Json(s->economy() != nullptr)},
                                                 {"inventory", Json(s->inventory() != nullptr)},
                                                 {"shops", Json(s->shops() != nullptr)},
                                                 {"property", Json(s->property() != nullptr)},
                                                 {"completed", Json(st.completed)},
                                                 {"failed", Json(st.failed)},
                                                 {"rejected", Json(st.rejected)},
                                                 {"timed_out", Json(st.timed_out)},
                                                 {"pending", Json(st.pending)}}));
                     });

    if (services.economy() != nullptr) {
        out.emplace_back(CommandSpec{"gameplay balance", "A character's balances in one currency", std::string(server_perm::kRead),
                                     {ArgSpec{"character_id", ArgType::Word}, ArgSpec{"currency", ArgType::Word}}},
                         [s](const Invoker&, const CommandArgs& a) {
                             auto ch = s->characters().get(a.text("character_id"));
                             if (!ch) return detail_server::fail(ch.error());
                             auto accounts = s->economy()->accounts({"character", ch.value().id});
                             if (!accounts) return detail_server::fail(accounts.error());
                             std::string text = ch.value().name + ":";
                             server::JsonObject balances;
                             for (const auto& acc : accounts.value()) {
                                 if (acc.currency != a.text("currency")) continue;
                                 text += " " + acc.kind + " " + std::to_string(acc.balance);
                                 balances.emplace_back(acc.kind, Json(acc.balance));
                             }
                             return CommandResult::success(text, Json(std::move(balances)));
                         });
        out.emplace_back(CommandSpec{"gameplay grant", "Create money in a character's bank account (minor units)",
                                     std::string(server_perm::kEconomyAdmin),
                                     {ArgSpec{"character_id", ArgType::Word}, ArgSpec{"currency", ArgType::Word},
                                      ArgSpec{"amount", ArgType::Integer, true, "minor units", 1, options.max_grant},
                                      ArgSpec{"reason", ArgType::Text, false}}},
                         [s](const Invoker& who, const CommandArgs& a) {
                             auto ch = s->characters().get(a.text("character_id"));
                             if (!ch) return detail_server::fail(ch.error());
                             const std::string reason = a.has("reason") ? a.text("reason") : std::string("admin grant");
                             auto r = s->economy()->grant(Actor{"admin:" + who.identity}, {"character", ch.value().id}, a.text("currency"),
                                                          "bank", a.integer("amount"), reason.substr(0, 128));
                             if (!r) return detail_server::fail(r.error());
                             return CommandResult::success("granted " + std::to_string(a.integer("amount")) + " " + a.text("currency") +
                                                               " to " + ch.value().name + "; bank balance " + std::to_string(r.value().to_balance),
                                                           Json::object({{"transaction_id", Json(r.value().transaction_id)},
                                                                         {"balance", Json(r.value().to_balance)}}));
                         });
    }

    if (SessionCoordinator* c = options.sessions) {
        out.emplace_back(CommandSpec{"gameplay sessions", "Player sessions: state, account and active character", std::string(server_perm::kRead), {}},
                         [c](const Invoker&, const CommandArgs&) {
                             std::string text;
                             server::JsonArray rows;
                             for (const auto& i : c->sessions()) {
                                 text += i.session_id + " " + i.identity + " " + to_string(i.state) +
                                         (i.character_id.empty() ? std::string() : " " + i.character_id) + "\n";
                                 rows.push_back(Json::object({{"session", Json(i.session_id)},
                                                              {"identity", Json(i.identity)},
                                                              {"state", Json(to_string(i.state))},
                                                              {"character_id", Json(i.character_id)}}));
                             }
                             const auto st = c->stats();
                             text += std::to_string(st.active) + " active, " + std::to_string(st.authenticated) + " choosing, " +
                                     std::to_string(st.suspended) + " suspended";
                             return CommandResult::success(text, Json(std::move(rows)));
                         });
    }

    if (!options.backup_directory.empty()) {
        out.emplace_back(CommandSpec{"gameplay backup", "Write a consistent copy of the database into the backup folder",
                                     std::string(server_perm::kBackup), {ArgSpec{"file", ArgType::Word}}},
                         [s, dir = options.backup_directory](const Invoker&, const CommandArgs& a) {
                             const std::string name = a.text("file");
                             if (!detail_server::valid_backup_name(name))
                                 return CommandResult::failure(server::ErrorCode::InvalidArgument,
                                                               "file must be 1-64 letters, digits, '.', '_' or '-'");
                             std::error_code ec;
                             std::filesystem::create_directories(dir, ec);
                             const auto target = dir / name;
                             if (std::filesystem::exists(target, ec))
                                 return CommandResult::failure(server::ErrorCode::AlreadyExists, "a backup with this name exists");
                             const auto st = s->database().backup(target);
                             if (!st) return detail_server::fail(st);
                             return CommandResult::success("backup written: " + name, Json::object({{"file", Json(name)}}));
                         });
    }
    return out;
}

/// Registers the commands with the server. Fails if a name is already taken.
inline server::Status register_server_commands(server::ServerManager& server, GameplayServices& services, ServerCommandOptions options = {}) {
    for (auto& [spec, handler] : server_commands(services, std::move(options))) {
        auto st = server.register_command(std::move(spec), std::move(handler));
        if (!st) return st;
    }
    return {};
}

} // namespace msix::gameplay
