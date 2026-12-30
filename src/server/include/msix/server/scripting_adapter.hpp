// Connects the MSix scripting and resource framework (msix_scripting) to the server
// management framework. Header-only: include it only in a program that links both
// msix::server and msix::scripting; msix_server itself does not depend on scripting.
//
//   msix::server::ScriptingResourceController resources(*resource_manager);
//   options.resources = &resources;
//   ...
//   msix::server::ScriptingErrorForwarder errors(*server);      // after create()
//   resource_manager->set_observer(&errors);
//   msix::server::register_script_command(*server, *resource_manager);
#pragma once

#include "msix/scripting/resource_manager.hpp"
#include "msix/server/server.hpp"

#include <string>
#include <vector>

namespace msix::server {

/// Converts a scripting Status (resource lifecycle) to a server Status.
inline Status from_script_status(const script::Status& st) {
    if (st.ok()) return {};
    switch (st.code()) {
    case script::ErrorCode::NotFound: return {ErrorCode::NotFound, st.message()};
    case script::ErrorCode::PermissionDenied: return {ErrorCode::PermissionDenied, st.message()};
    case script::ErrorCode::LimitExceeded: return {ErrorCode::LimitExceeded, st.message()};
    case script::ErrorCode::InvalidArgument: return {ErrorCode::InvalidArgument, st.message()};
    default: return {ErrorCode::InvalidState, std::string(script::to_string(st.code())) + ": " + st.message()};
    }
}

/// IResourceController over a script::ResourceManager (same owner thread).
class ScriptingResourceController final : public IResourceController {
public:
    explicit ScriptingResourceController(script::ResourceManager& manager) : m_(manager) {}

    std::vector<ResourceStatus> resources() override {
        std::vector<ResourceStatus> out;
        for (const auto& r : m_.resources())
            out.push_back({r.id, script::to_string(r.state), r.version.to_string(), r.last_error, r.memory_bytes});
        return out;
    }
    Status start(std::string_view id) override { return from_script_status(m_.start(id)); }
    Status stop(std::string_view id) override { return from_script_status(m_.stop(id)); }
    Status restart(std::string_view id) override { return from_script_status(m_.restart(id)); }
    Status start_all() override { return from_script_status(m_.start_all()); }
    void stop_all() override { m_.stop_all(); }

private:
    script::ResourceManager& m_;
};

/// Reports script errors and failed resources to the server's monitoring (recent errors
/// and health). Register with ResourceManager::set_observer; it must outlive that use.
class ScriptingErrorForwarder final : public script::IResourceObserver {
public:
    explicit ScriptingErrorForwarder(ServerManager& server) : s_(server) {}
    void on_state_changed(const std::string& resource, script::ResourceState, script::ResourceState to,
                          const std::string& reason) override {
        if (to == script::ResourceState::Failed) s_.report_error("resource:" + resource, "failed: " + reason);
    }
    void on_script_error(const script::ScriptErrorInfo& e) override {
        s_.report_error("resource:" + e.resource, e.context + ": " + e.status.message());
    }

private:
    ServerManager& s_;
};

/// Registers the administrative command "script <name> [args...]", which runs a command
/// registered by a resource (msix.commands.register) with the invoker's identity. It
/// requires the permission resources.commands; the resource's own checks still apply.
inline Status register_script_command(ServerManager& server, script::ResourceManager& resources) {
    CommandSpec spec{"script", "Run a command registered by a resource", std::string(perm::kResourcesCommands),
                     {ArgSpec{"name", ArgType::Word}, ArgSpec{"args", ArgType::Text, false}}};
    return server.register_command(std::move(spec), [&resources](const Invoker& who, const CommandArgs& a) {
        // The words as the invoker quoted them: not joined and split again.
        const std::vector<std::string>& words = a.words("args");
        auto r = resources.execute_command(a.text("name"), words,script::CommandInvoker{who.identity, who.source == InvocationSource::Console});
        if (!r) return CommandResult::failure(from_script_status(r.error()).code(), r.error().message());
        const auto& v = r.value();
        return CommandResult::success(v.is_string() ? v.as_string() : v.to_string());
    });
}

} // namespace msix::server
