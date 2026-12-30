// Game-side resource policy (C010): what one UI resource may do, read from its INSTALLED manifest
// (never from the UI host, which is untrusted), mirroring the msix_ui rules so the game
// enforces the same grants the UI host does. If a UI host is compromised, it still cannot make the game
// call outside its resource's grants or deliver events the resource did not declare.
//
// Manifest (msix_ui format, plus an optional game-side "sixm" block the UI host ignores):
//   { "id": "bank", "version": "1.0.0", "title": "Bank", "entry": "index.html",
//     "permissions": ["app.call:bank.*", "app.events:wallet.changed"],
//     "sixm": { "kind": "panel", "width": 980, "height": 620, "z": 2, "hotkey": "F4", "domain": "menus" } }
//
// Source version: msix_ui at 3dd7b79 (src/core/permissions.cpp parse_permission and
// scope_matches, src/host/host.cpp default permission_policy). msix_ui's permission namespace is still
// provisional: update this file and runtime.ui.policy whenever permissions.cpp changes. When the game
// lets a page open other views (msix_ui ui.open:<view>, not wired yet), check it with the same scope
// matching; "*" grants are refused, so a page can open only named views.
//
// Grant matching is msix_ui's scope_matches: exact, or "prefix.*" for a namespace (the request must be
// longer than the prefix). A whole-capability grant ("app.call:*") is refused, as msix_ui's default policy
// refuses it for untrusted content.
#pragma once

#include "msix/runtime/sdk/json.hpp"

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace msix::rt::ui {

enum class ResourceKind {
    hud,        ///< full surface, under menus, never takes input (status, notifications)
    panel,      ///< a centred box of width x height, takes input while open
    fullscreen, ///< the whole surface, takes input while open (character creators, maps)
    anchored,   ///< a width x height box pinned to an edge or corner (phones, side panels), takes input
    embedded    ///< placed by the game inside another resource's area (phone apps); never opened by a hotkey
};

/// Where an anchored resource sits (C012).
enum class Anchor { center, top_left, top, top_right, left, right, bottom_left, bottom, bottom_right };

struct ResourcePlacement {
    ResourceKind kind = ResourceKind::panel;
    std::int32_t width = 980, height = 620; ///< CSS pixels (panels); scaled by the display scale
    std::int32_t z = 2;
    std::uint32_t hotkey = 0;               ///< virtual key (F2-F12) that toggles it; 0 = none
    std::string domain;                     ///< trust domain (UI host); empty = decided by the game
    bool open = false;                      ///< opened with the game (default: true for hud, false otherwise)
    Anchor anchor = Anchor::bottom_right;   ///< anchored: the edge or corner
    std::int32_t margin = 24;               ///< anchored: CSS pixels from that edge (0-512)
};

class ResourcePolicy {
public:
    std::string id, title;
    std::vector<std::string> app_calls, app_events, script_calls, script_events; ///< granted scopes (manifest ∩ default policy)
    std::vector<std::string> rejected;              ///< grants refused (whole capabilities, bad syntax)
    std::optional<ResourcePlacement> placement;     ///< from the "sixm" block, if present
    std::string error;                              ///< non-empty: the manifest is unusable
    std::string manifest_text;                      ///< the manifest as installed, for game extensions (C012 phone apps)

    /// msix_ui's scope_matches.
    [[nodiscard]] static bool scope_matches(std::string_view granted, std::string_view requested) noexcept {
        if (granted == "*")
            return !requested.empty();
        if (granted.size() >= 2 && granted.substr(granted.size() - 2) == ".*") {
            const std::string_view prefix = granted.substr(0, granted.size() - 1); // keeps the '.'
            return requested.size() > prefix.size() && requested.substr(0, prefix.size()) == prefix;
        }
        return granted == requested;
    }
    /// A page may call `method`: it needs an app.call grant matching the method's declared permission
    /// scope (MethodTable), or the method name when none is declared.
    [[nodiscard]] bool may_call(std::string_view required_scope) const noexcept { return any(app_calls, required_scope); }
    /// A page may call a script function (a BRIDGE call of kind "script"): it needs a script.call grant.
    [[nodiscard]] bool may_script_call(std::string_view function) const noexcept { return any(script_calls, function); }
    /// An event may reach the resource: app events need app.events, script-sourced ones script.events.
    [[nodiscard]] bool may_receive(std::string_view event, bool script = false) const noexcept {
        return any(script ? script_events : app_events, event);
    }
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }

    /// Parses manifest JSON text. `expected_id` (the folder name) must match "id".
    [[nodiscard]] static ResourcePolicy parse(std::string_view text, std::string_view expected_id) {
        ResourcePolicy p;
        json::Value doc;
        json::ParseError err;
        if (!json::parse(text, doc, err) || !doc.is_object()) {
            p.error = "manifest is not a JSON object";
            return p;
        }
        const auto* id = doc.find("id");
        if (!id || !id->is_string() || id->string().empty() || id->string().size() > 64) {
            p.error = "manifest id missing or invalid";
            return p;
        }
        p.id = id->string();
        p.manifest_text = std::string(text);
        if (!expected_id.empty() && p.id != expected_id) {
            p.error = "manifest id does not match its folder";
            return p;
        }
        if (const auto* t = doc.find("title"); t && t->is_string())
            p.title = t->string();
        if (const auto* perms = doc.find("permissions")) {
            // msix_ui parse_permission: a manifest the UI host refuses is refused here too; of the valid
            // grants only what the default permission_policy keeps is granted (manifest ∩ policy).
            if (!perms->is_array() || perms->array().size() > 128) {
                p.error = "permissions must be an array of at most 128 entries";
                return p;
            }
            for (const auto& v : perms->array()) {
                if (!v.is_string() || v.string().empty() || v.string().size() > 256) {
                    p.error = "permission entries must be strings of 1-256 characters";
                    return p;
                }
                const std::string& s = v.string();
                const auto colon = s.find(':');
                const std::string cap = s.substr(0, colon);
                const std::string scope = colon == std::string::npos ? "" : s.substr(colon + 1);
                const int kind = capability_kind(cap); // 0 unknown, 1 name scope, 2 no scope, 3 origin scope
                if (kind == 0 || (kind == 2 && colon != std::string::npos) || (kind != 2 && scope.empty()) ||
                    (kind == 1 && !valid_name_scope(scope))) {
                    p.error = "permission \"" + s + "\" is not valid";
                    return p;
                }
                // Default policy: never a whole capability, never network, CSP relaxation or eval.
                if (scope == "*" || cap == "net.connect" || cap == "content.inline-scripts" || cap == "content.eval") {
                    p.rejected.push_back(s);
                    continue;
                }
                if (cap == "app.call")
                    p.app_calls.push_back(scope);
                else if (cap == "app.events")
                    p.app_events.push_back(scope);
                else if (cap == "script.call")
                    p.script_calls.push_back(scope);
                else if (cap == "script.events")
                    p.script_events.push_back(scope);
            }
        }
        if (const auto* sx = doc.find("sixm"); sx && sx->is_object()) {
            ResourcePlacement pl;
            if (const auto* k = sx->find("kind"); k && k->is_string()) {
                if (k->string() == "hud")
                    pl.kind = ResourceKind::hud;
                else if (k->string() == "fullscreen")
                    pl.kind = ResourceKind::fullscreen;
                else if (k->string() == "panel")
                    pl.kind = ResourceKind::panel;
                else if (k->string() == "anchored")
                    pl.kind = ResourceKind::anchored;
                else if (k->string() == "embedded")
                    pl.kind = ResourceKind::embedded;
                else {
                    p.error = "sixm.kind must be hud, panel, fullscreen, anchored or embedded";
                    return p;
                }
            }
            auto number = [&](const char* key, std::int32_t lo, std::int32_t hi, std::int32_t& out) {
                if (const auto* v = sx->find(key); v && v->is_number()) {
                    const double d = v->number();
                    if (d < lo || d > hi) {
                        p.error = std::string("sixm.") + key + " out of range";
                        return false;
                    }
                    out = static_cast<std::int32_t>(d);
                }
                return true;
            };
            if (!number("width", 64, 8192, pl.width) || !number("height", 64, 8192, pl.height) ||
                !number("z", -100, 100, pl.z) || !number("margin", 0, 512, pl.margin))
                return p;
            if (const auto* a = sx->find("anchor"); a && a->is_string()) {
                static constexpr std::pair<std::string_view, Anchor> names[] = {
                    {"center", Anchor::center}, {"top-left", Anchor::top_left}, {"top", Anchor::top},
                    {"top-right", Anchor::top_right}, {"left", Anchor::left}, {"right", Anchor::right},
                    {"bottom-left", Anchor::bottom_left}, {"bottom", Anchor::bottom}, {"bottom-right", Anchor::bottom_right}};
                bool found = false;
                for (const auto& [n, v] : names)
                    if (a->string() == n) {
                        pl.anchor = v;
                        found = true;
                    }
                if (!found) {
                    p.error = "sixm.anchor must be center, top-left, top, top-right, left, right, bottom-left, bottom or bottom-right";
                    return p;
                }
            }
            if (const auto* h = sx->find("hotkey"); h && h->is_string()) {
                if (pl.kind == ResourceKind::embedded) {
                    p.error = "sixm.hotkey: an embedded resource is opened by the resource that hosts it";
                    return p;
                }
                pl.hotkey = hotkey_of(h->string());
                if (!pl.hotkey) {
                    p.error = "sixm.hotkey must be F2..F12";
                    return p;
                }
            }
            if (const auto* d = sx->find("domain"); d && d->is_string()) {
                if (!valid_domain(d->string())) {
                    p.error = "sixm.domain must be 1-32 characters a-z 0-9 - _";
                    return p;
                }
                pl.domain = d->string();
            }
            pl.open = pl.kind == ResourceKind::hud;
            if (const auto* o = sx->find("open"); o && o->is_bool())
                pl.open = o->boolean();
            p.placement = pl;
        }
        return p;
    }

    /// Reads <resources>/<id>/manifest.json.
    [[nodiscard]] static ResourcePolicy load(const std::filesystem::path& resources_dir, const std::string& id) {
        std::ifstream in(resources_dir / id / "manifest.json", std::ios::binary);
        if (!in) {
            ResourcePolicy p;
            p.id = id;
            p.error = "no manifest.json";
            return p;
        }
        std::ostringstream s;
        s << in.rdbuf();
        if (s.str().size() > 64 * 1024) {
            ResourcePolicy p;
            p.id = id;
            p.error = "manifest larger than 64 KiB";
            return p;
        }
        return parse(s.str(), id);
    }

    /// "F2".."F12" -> VK_F2..VK_F12; 0 otherwise.
    [[nodiscard]] static std::uint32_t hotkey_of(std::string_view s) noexcept {
        if (s.size() < 2 || s.size() > 3 || (s[0] != 'F' && s[0] != 'f'))
            return 0;
        int n = 0;
        for (std::size_t i = 1; i < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9')
                return 0;
            n = n * 10 + (s[i] - '0');
        }
        return n >= 2 && n <= 12 ? static_cast<std::uint32_t>(0x70 + n - 1) : 0; // VK_F1 = 0x70
    }

private:
    static bool any(const std::vector<std::string>& grants, std::string_view name) noexcept {
        if (name.empty())
            return false;
        for (const auto& g : grants)
            if (scope_matches(g, name))
                return true;
        return false;
    }
    /// msix_ui's capability table: 1 = name scope, 2 = no scope, 3 = origin scope, 0 = unknown.
    static int capability_kind(const std::string& c) noexcept {
        if (c == "app.call" || c == "app.events" || c == "script.call" || c == "script.events" || c == "ui.open")
            return 1;
        if (c == "ui.focus" || c == "content.inline-scripts" || c == "content.eval")
            return 2;
        if (c == "net.connect")
            return 3;
        return 0;
    }
    /// A dotted name; "*" allowed only as the whole last segment ("bank.*", or "*" itself).
    static bool valid_name_scope(const std::string& s) noexcept {
        if (s.empty() || s.front() == '.' || s.back() == '.')
            return false;
        for (std::size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '*') {
                if (i != s.size() - 1 || (i > 0 && s[i - 1] != '.'))
                    return false;
            } else if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-')) {
                return false;
            } else if (c == '.' && i > 0 && s[i - 1] == '.') {
                return false;
            }
        }
        return true;
    }
    static bool valid_domain(const std::string& s) noexcept {
        if (s.empty() || s.size() > 32)
            return false;
        for (char c : s)
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
                return false;
        return true;
    }
};

/// The permission each page method requires, as the UI host's method table declares it (msix_ui
/// MethodOptions::permission). A method without a declared permission requires "app.call:<method>".
/// Format: the msix_ui SDK API file, {"methods": {"bank.deposit": {"permission": "app.call:bank.deposit"}, ...}}.
class MethodTable {
public:
    [[nodiscard]] static MethodTable parse(std::string_view text) {
        MethodTable t;
        json::Value doc;
        json::ParseError err;
        if (!json::parse(text, doc, err) || !doc.is_object())
            return t;
        if (const auto* m = doc.find("methods"); m && m->is_object())
            for (const auto& [name, spec] : m->object())
                if (spec.is_object())
                    if (const auto* p = spec.find("permission"); p && p->is_string())
                        t.declared_.emplace_back(name, p->string());
        return t;
    }
    [[nodiscard]] static MethodTable load(const std::filesystem::path& file) {
        std::ifstream in(file, std::ios::binary);
        if (!in)
            return {};
        std::ostringstream s;
        s << in.rdbuf();
        return parse(s.str());
    }
    /// The app.call scope `method` requires, or nullopt if its declared permission is not an app.call
    /// (then no page grant can reach it through the game).
    [[nodiscard]] std::optional<std::string> required_scope(std::string_view method) const {
        for (const auto& [name, permission] : declared_)
            if (name == method) {
                constexpr std::string_view cap = "app.call:";
                if (permission.compare(0, cap.size(), cap) != 0)
                    return std::nullopt;
                return permission.substr(cap.size());
            }
        return std::string(method);
    }
    [[nodiscard]] std::size_t size() const noexcept { return declared_.size(); }
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& declared() const noexcept { return declared_; }
    /// The permission `method` declares, if it is declared.
    [[nodiscard]] std::optional<std::string> permission_of(std::string_view method) const {
        for (const auto& [name, permission] : declared_)
            if (name == method)
                return permission;
        return std::nullopt;
    }
    /// C012: adds a method another table (a resource's api.json) declares. The first declaration of a name
    /// wins: a later one is accepted only if it declares the same permission (returns false otherwise).
    bool add(std::string name, std::string permission) {
        if (auto existing = permission_of(name))
            return *existing == permission;
        declared_.emplace_back(std::move(name), std::move(permission));
        return true;
    }

private:
    std::vector<std::pair<std::string, std::string>> declared_;
};

} // namespace msix::rt::ui
