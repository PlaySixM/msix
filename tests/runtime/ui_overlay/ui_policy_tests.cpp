// C010 game-side UI policy tests (no window): resource manifests and grants (mirroring
// the msix_ui rules at 3dd7b79), method permission tables, and controller navigation.
//
//   msix_rt_ui_policy_tests
#include "msix/runtime/ui_bridge/gamepad.hpp"
#include "msix/runtime/ui_bridge/overlay_present.hpp"
#include "msix/runtime/ui_bridge/pad_chord.hpp"
#include "msix/runtime/ui_bridge/page_files.hpp"
#include "msix/runtime/ui_bridge/resource_policy.hpp"

#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace msix::rt::ui;

namespace {
int g_failures = 0, g_checks = 0;
#define CHECK(c)                                                                                                      \
    do {                                                                                                              \
        ++g_checks;                                                                                                   \
        if (!(c)) {                                                                                                   \
            ++g_failures;                                                                                             \
            std::printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #c);                                              \
        }                                                                                                             \
    } while (0)

ResourcePolicy manifest(const std::string& permissions, const std::string& sixm = "", const std::string& id = "bank") {
    std::string m = "{\"id\":\"" + id + "\",\"version\":\"1.0.0\",\"title\":\"T\",\"entry\":\"index.html\",\"permissions\":[" +
                    permissions + "]";
    if (!sixm.empty())
        m += ",\"sixm\":" + sixm;
    return ResourcePolicy::parse(m + "}", id);
}

void test_scope_matching() {
    // msix_ui scope_matches.
    CHECK(ResourcePolicy::scope_matches("bank.*", "bank.transfer"));
    CHECK(ResourcePolicy::scope_matches("bank.*", "bank.a.b")); // any depth
    CHECK(!ResourcePolicy::scope_matches("bank.*", "bank"));    // never the namespace itself
    CHECK(!ResourcePolicy::scope_matches("bank.*", "bank."));
    CHECK(!ResourcePolicy::scope_matches("bank.*", "banking.x"));
    CHECK(ResourcePolicy::scope_matches("bank.deposit", "bank.deposit"));
    CHECK(!ResourcePolicy::scope_matches("bank.deposit", "Bank.deposit")); // case-sensitive
    CHECK(!ResourcePolicy::scope_matches("bank.deposit", "bank.deposit2"));
    CHECK(ResourcePolicy::scope_matches("*", "x") && !ResourcePolicy::scope_matches("*", ""));
}

void test_manifests() {
    auto p = manifest("\"app.call:bank.*\",\"app.events:wallet.changed\",\"script.events:jobs.changed\",\"ui.focus\"");
    CHECK(p.ok() && p.id == "bank" && !p.placement);
    CHECK(p.may_call("bank.deposit") && !p.may_call("inventory.drop") && !p.may_call("bank"));
    CHECK(p.may_receive("wallet.changed") && !p.may_receive("inventory.changed"));
    CHECK(p.may_receive("jobs.changed", true) && !p.may_receive("jobs.changed", false)); // script events
    CHECK(!p.may_receive("wallet.changed", true));
    // Script functions (BRIDGE calls of kind "script") need script.call; app.call grants do not cover them.
    p = manifest("\"script.call:characters.*\",\"app.call:bank.*\"", "", "character");
    CHECK(p.ok() && p.may_script_call("characters.create") && !p.may_call("characters.create"));
    CHECK(!p.may_script_call("bank.deposit") && p.may_call("bank.deposit"));

    // The default policy: whole capabilities, network, CSP relaxation and eval are never granted.
    p = manifest("\"app.call:*\",\"app.events:*\",\"net.connect:https://example.com\",\"content.eval\",\"content.inline-scripts\","
                 "\"app.call:bank.summary\"");
    CHECK(p.ok() && p.rejected.size() == 5 && p.app_calls.size() == 1 && p.app_events.empty());
    CHECK(!p.may_call("inventory.drop") && p.may_call("bank.summary"));

    // Manifests the UI host refuses are refused here too.
    CHECK(!manifest("\"app.cal:bank.*\"").ok());       // unknown capability
    CHECK(!manifest("\"ui.focus:x\"").ok());           // scope on a scopeless capability
    CHECK(!manifest("\"app.call\"").ok());             // missing scope
    CHECK(!manifest("\"app.call:bank.*.x\"").ok());    // '*' only as the last segment
    CHECK(!manifest("\"app.call:ba*\"").ok());         // '*' must be a whole segment
    CHECK(!manifest("\"app.call:.bank\"").ok());
    CHECK(!manifest("\"app.call:bank..x\"").ok());
    CHECK(!manifest("42").ok());                       // not a string
    CHECK(!manifest("\"app.call:" + std::string(250, 'a') + "\"").ok()); // over 256 characters
    std::string many;
    for (int i = 0; i < 129; ++i)
        many += (i ? "," : "") + std::string("\"app.call:m") + std::to_string(i) + "\"";
    CHECK(!manifest(many).ok()); // more than 128
    CHECK(!ResourcePolicy::parse("{\"id\":\"other\",\"permissions\":[]}", "bank").ok()); // id must match its folder
    CHECK(!ResourcePolicy::parse("not json", "bank").ok());

    // The game-side "sixm" block.
    p = manifest("\"app.call:phone.*\"", "{\"kind\":\"fullscreen\",\"z\":5,\"hotkey\":\"F6\",\"domain\":\"phone\"}", "phone");
    CHECK(p.ok() && p.placement && p.placement->kind == ResourceKind::fullscreen && p.placement->z == 5 &&
          p.placement->hotkey == VK_F6 && p.placement->domain == "phone");
    p = manifest("", "{\"kind\":\"hud\"}", "hud");
    CHECK(p.ok() && p.placement && p.placement->kind == ResourceKind::hud && p.placement->hotkey == 0 && p.placement->open);
    p = manifest("", "{\"kind\":\"hud\",\"open\":false}", "hud");
    CHECK(p.ok() && !p.placement->open);
    p = manifest("", "{\"kind\":\"panel\"}");
    CHECK(p.ok() && !p.placement->open);
    p = manifest("", "{\"kind\":\"panel\",\"width\":640,\"height\":480}");
    CHECK(p.ok() && p.placement->width == 640 && p.placement->height == 480);
    CHECK(!manifest("", "{\"kind\":\"window\"}").ok());
    CHECK(!manifest("", "{\"width\":0}").ok());
    CHECK(!manifest("", "{\"height\":100000}").ok());
    CHECK(!manifest("", "{\"hotkey\":\"F1\"}").ok());
    CHECK(!manifest("", "{\"hotkey\":\"Enter\"}").ok());
    CHECK(!manifest("", "{\"domain\":\"Bad Domain\"}").ok());
    CHECK(ResourcePolicy::hotkey_of("F12") == VK_F12 && ResourcePolicy::hotkey_of("f2") == VK_F2 &&
          ResourcePolicy::hotkey_of("F13") == 0 && ResourcePolicy::hotkey_of("F") == 0);
}

// C012: anchored boxes (phones), embedded resources (phone apps), the manifest kept for game extensions.
void test_c012_placement() {
    auto p = manifest("\"app.call:phone.shell.*\"",
                      "{\"kind\":\"anchored\",\"anchor\":\"bottom-right\",\"width\":360,\"height\":740,\"margin\":32,\"hotkey\":\"F6\"}", "phone");
    CHECK(p.ok() && p.placement && p.placement->kind == ResourceKind::anchored && p.placement->anchor == Anchor::bottom_right &&
          p.placement->margin == 32 && p.placement->width == 360 && !p.placement->open);
    CHECK(p.manifest_text.find("\"anchored\"") != std::string::npos);
    p = manifest("", "{\"kind\":\"anchored\",\"anchor\":\"top-left\"}", "phone");
    CHECK(p.ok() && p.placement->anchor == Anchor::top_left && p.placement->margin == 24);
    p = manifest("", "{\"kind\":\"anchored\",\"anchor\":\"middle\"}", "phone");
    CHECK(!p.ok());
    p = manifest("", "{\"kind\":\"anchored\",\"margin\":600}", "phone");
    CHECK(!p.ok());
    p = manifest("", "{\"kind\":\"embedded\"}", "bankapp");
    CHECK(p.ok() && p.placement->kind == ResourceKind::embedded && !p.placement->open);
    p = manifest("", "{\"kind\":\"embedded\",\"hotkey\":\"F7\"}", "bankapp");
    CHECK(!p.ok()); // an embedded resource is opened by its host, never by a key
    p = manifest("", "{\"kind\":\"window\"}", "x");
    CHECK(!p.ok());
}

void test_method_table() {
    const auto t = MethodTable::parse(R"({"methods":{
        "inventory.drop":{"permission":"app.call:inventory.drop"},
        "bank.deposit":{"permission":"app.call:bank.write"},
        "admin.kick":{"permission":"script.call:admin.kick"},
        "wallet.get":{}}})");
    CHECK(t.size() == 3);
    CHECK(t.required_scope("inventory.drop") == std::optional<std::string>("inventory.drop"));
    CHECK(t.required_scope("bank.deposit") == std::optional<std::string>("bank.write")); // the declared one
    CHECK(!t.required_scope("admin.kick"));                                            // no app.call reaches it
    CHECK(t.required_scope("wallet.get") == std::optional<std::string>("wallet.get")); // undeclared: its name
    CHECK(t.required_scope("other.x") == std::optional<std::string>("other.x"));
    auto p = manifest("\"app.call:bank.deposit\"");
    CHECK(!p.may_call(*t.required_scope("bank.deposit"))); // granted the name, but the method needs bank.write
}

// Controller navigation with an injected pad.
struct Pad {
    PadState s{true};
};
std::vector<std::string> describe(std::vector<GamepadNavigator::Event>& ev) {
    std::vector<std::string> out;
    for (auto& e : ev) {
        const auto& x = e.get();
        std::string d = x.kind == MSIX_RT_INPUT_KEY_DOWN ? "down" : x.kind == MSIX_RT_INPUT_KEY_UP ? "up" : "text";
        if (x.kind != MSIX_RT_INPUT_TEXT)
            d += ":" + std::to_string(x.virtual_key);
        else
            d += ":" + std::string(static_cast<const char*>(x.text.data), x.text.size);
        if (x.modifiers & MSIX_RT_MOD_SHIFT)
            d += "+shift";
        if (x.flags & MSIX_RT_INPUT_FLAG_REPEAT)
            d += "+repeat";
        out.push_back(d);
    }
    ev.clear();
    return out;
}
void test_pad_chord() {
    constexpr std::uint16_t hold = XINPUT_GAMEPAD_RIGHT_SHOULDER, press = XINPUT_GAMEPAD_DPAD_DOWN;
    std::uint16_t buttons = 0;
    bool connected = true;
    int looks = 0;
    PadChord chord(hold, press, [&](PadState& s) {
        ++looks;
        s.connected = connected;
        s.buttons = buttons;
        return connected;
    });
    std::uint64_t t = 1000;
    const auto fires = [&](std::uint16_t b) {
        buttons = b;
        t += 40;
        return chord.poll(t);
    };
    CHECK(!fires(0) && !fires(hold));
    CHECK(fires(hold | press));
    CHECK(!fires(hold | press)); // once for each press
    CHECK(!fires(hold) && fires(hold | press));
    CHECK(!fires(0) && !fires(press) && !fires(hold | press)); // the other way round is not the chord
    CHECK(!fires(0) && !fires(hold | press | XINPUT_GAMEPAD_A));
    CHECK(!fires(0));
    chord.reset();
    CHECK(!fires(hold | press)); // held since before the reset
    // A loop of 1000 polls a second looks 30 times, and without a controller hardly ever.
    looks = 0;
    for (int i = 0; i < 1000; ++i)
        (void)chord.poll(++t);
    CHECK(looks >= 25 && looks <= 32);
    connected = false;
    (void)chord.poll(t += 40);
    looks = 0;
    for (int i = 0; i < 900; ++i)
        (void)chord.poll(++t);
    CHECK(looks == 0);
}

void test_gamepad() {
    Pad pad;
    GamepadNavigator nav([&](PadState& s) {
        s = pad.s;
        return true;
    });
    std::vector<GamepadNavigator::Event> ev;
    std::vector<std::uint32_t> hot;
    nav.poll(1000, ev, &hot);
    CHECK(ev.empty() && hot.empty());

    pad.s.buttons = XINPUT_GAMEPAD_A; // A: Enter with its "\r" text, then up on release
    nav.poll(1010, ev, &hot);
    auto d = describe(ev);
    CHECK(d.size() == 2 && d[0] == "down:13" && d[1] == "text:\r");
    pad.s.buttons = 0;
    nav.poll(1020, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 1 && d[0] == "up:13");

    pad.s.buttons = XINPUT_GAMEPAD_LEFT_SHOULDER; // LB: Shift+Tab with "\t"
    nav.poll(1030, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 2 && d[0] == "down:9+shift" && d[1] == "text:\t+shift");
    pad.s.buttons = XINPUT_GAMEPAD_X; // LB released, X pressed: Space with " "
    nav.poll(1040, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 3 && d[0] == "down:32" && d[1] == "text: " && d[2] == "up:9+shift");
    pad.s.buttons = XINPUT_GAMEPAD_B; // B: Escape, no text
    nav.poll(1050, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 2 && d[0] == "down:27" && d[1] == "up:32");

    // D-pad repeats after 400 ms, then every 90 ms.
    pad.s.buttons = XINPUT_GAMEPAD_DPAD_DOWN;
    nav.poll(2000, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 2 && d[0] == "down:40" && d[1] == "up:27");
    nav.poll(2300, ev, &hot);
    CHECK(describe(ev).empty());
    nav.poll(2400, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 1 && d[0] == "down:40+repeat");
    nav.poll(2450, ev, &hot);
    CHECK(describe(ev).empty());
    nav.poll(2490, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 1 && d[0] == "down:40+repeat");

    // The stick acts as the D-pad past half deflection; the triggers as Page Up/Down past half pull.
    pad.s.buttons = 0;
    pad.s.thumb_lx = 30000;
    pad.s.right_trigger = 200;
    nav.poll(3000, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 3 && d[0] == "up:40" && d[1] == "down:39" && d[2] == "down:34");
    pad.s.thumb_lx = 8000; // inside half deflection: released
    pad.s.right_trigger = 0;
    nav.poll(3010, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 2 && d[0] == "up:39" && d[1] == "up:34");

    // View and Menu are pad hotkeys for the game, never page keys.
    pad.s.thumb_lx = 0;
    pad.s.buttons = XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
    nav.poll(4000, ev, &hot);
    CHECK(ev.empty() && hot.size() == 2 && hot[0] == 0xD0 && hot[1] == 0xCF);
    hot.clear();
    nav.poll(4010, ev, &hot); // held: no repeat
    CHECK(hot.empty());

    // Disconnecting releases every held key; reset does the same when the menu loses the input.
    pad.s.buttons = XINPUT_GAMEPAD_DPAD_UP;
    nav.poll(5000, ev, &hot);
    describe(ev);
    pad.s.connected = false;
    nav.poll(5010, ev, &hot);
    d = describe(ev);
    CHECK(d.size() == 1 && d[0] == "up:38");
    pad.s.connected = true;
    nav.poll(5020, ev, &hot);
    describe(ev);
    nav.reset(5030, ev);
    d = describe(ev);
    CHECK(d.size() == 1 && d[0] == "up:38");

    // No pad at all (the XInput source on a machine without one, or a failing source): no events.
    GamepadNavigator none([](PadState&) { return false; });
    none.poll(1, ev, &hot);
    CHECK(ev.empty());
}
} // namespace

// C012: the game's and each resource's method tables join the first; a name keeps its first permission.
void test_c012_method_merge() {
    auto t = MethodTable::parse(R"({"methods":{"bank.deposit":{"permission":"app.call:bank.deposit"}}})");
    const auto game = MethodTable::parse(R"({"methods":{"phone.app.notify":{"permission":"app.call:phone.app.notify"}}})");
    for (auto& [n, perm] : game.declared())
        CHECK(t.add(n, perm));
    CHECK(t.size() == 2 && t.required_scope("phone.app.notify") == std::optional<std::string>("phone.app.notify"));
    CHECK(t.add("taxi.book", "app.call:taxi.book"));
    CHECK(t.add("taxi.book", "app.call:taxi.book"));      // the same declaration again: fine
    CHECK(!t.add("bank.deposit", "app.call:taxi.book"));  // another permission for a taken name: refused
    CHECK(t.required_scope("bank.deposit") == std::optional<std::string>("bank.deposit"));
    CHECK(t.permission_of("taxi.book") == std::optional<std::string>("app.call:taxi.book") && !t.permission_of("nope"));
}

// The second way of showing pages: when it takes over, and what it hands to Windows. No window.
void test_present_rule() {
    PresentRule r;
    CHECK(!r.no_device(1000));
    CHECK(!r.no_device(1000 + PresentRule::kNoDeviceMs - 1)); // a driver update takes seconds
    CHECK(r.no_device(1000 + PresentRule::kNoDeviceMs));
    r.good();
    CHECK(!r.no_device(90000)); // counted anew
    CHECK(!r.all_presents_failed() && !r.all_presents_failed());
    r.good();
    CHECK(!r.all_presents_failed() && !r.all_presents_failed() && r.all_presents_failed());
}

void test_layered_pixels() {
    const std::uint32_t from[2][4] = {{0xFF112233u, 0u, 0x80402010u, 0xDEADu}, {0u, 0x01000000u, 0xFFFFFFFFu, 0xDEADu}};
    std::uint32_t to[2][3]{};
    layered_pixels(&to[0][0], from, sizeof from[0], 3, 2, false);
    CHECK(to[0][0] == 0xFF112233u && to[0][1] == 0u && to[0][2] == 0x80402010u);
    CHECK(to[1][0] == 0u && to[1][1] == 0x01000000u && to[1][2] == 0xFFFFFFFFu);
    layered_pixels(&to[0][0], from, sizeof from[0], 3, 2, true); // the mouse must not fall through a page's empty parts
    CHECK(to[0][0] == 0xFF112233u && to[0][1] == 0x01000000u && to[0][2] == 0x80402010u && to[1][0] == 0x01000000u);
}

// Every monitor of this machine is found on the card that drives it, and only there. Prints the log lines.
void test_describe_display() {
    ComPtr<IDXGIFactory1> f;
    CHECK(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))));
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        ComPtr<IDXGIOutput> o;
        for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; ++j, o.Reset()) {
            DXGI_OUTPUT_DESC od{};
            o->GetDesc(&od);
            const auto same = describe_display(od.Monitor, d.AdapterLuid), other = describe_display(od.Monitor, LUID{1, 0});
            std::printf("  %s\n  %s\n", same.c_str(), other.c_str());
            CHECK(same.find("monitor on the same card") == 0 && same.find(" bit, HDR ") != std::string::npos);
            CHECK(other.find("monitor on another card, ") == 0 && other.find("driver ") != std::string::npos);
        }
    }
    CHECK(describe_display(nullptr, LUID{}).find("monitor on no graphics card") == 0);
}

// ==== a page's files ====================================================================================

/// This thread as a user whom the mount manager (\\.\MountPointManager) does not let in, while the user's own files stay
/// readable: what an AppContainer is on the Windows 10 PCs where every page was blank. The token's restricting SID is the user
/// alone, and that device names only groups.
class NoMountManager {
public:
    NoMountManager() {
        HANDLE own = nullptr, restricted = nullptr;
        alignas(TOKEN_USER) unsigned char user[256];
        DWORD n = 0;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &own))
            return;
        SID_AND_ATTRIBUTES only{};
        if (GetTokenInformation(own, TokenUser, user, sizeof user, &n)) {
            only.Sid = reinterpret_cast<TOKEN_USER*>(user)->User.Sid;
            if (CreateRestrictedToken(own, 0, 0, nullptr, 0, nullptr, 1, &only, &restricted))
                on_ = ImpersonateLoggedOnUser(restricted) != FALSE;
        }
        CloseHandle(own);
        if (restricted)
            CloseHandle(restricted);
    }
    ~NoMountManager() {
        if (on_)
            RevertToSelf();
    }
    bool on() const { return on_; }

private:
    bool on_ = false;
};

void test_page_files() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path work = fs::temp_directory_path() / (L"msix-page-files-\u00e9 " + std::to_wstring(GetCurrentProcessId()));
    const fs::path root = work / "root", page = root / "acme-shop";
    fs::create_directories(page / "img", ec);
    fs::create_directories(work / "own", ec);
    std::ofstream(page / "manifest.json") << "{}";
    std::ofstream(page / "index.html") << "<p>shop</p>";
    std::ofstream(page / "img" / "a.svg") << "<svg/>";
    std::ofstream(work / "secret.txt") << "secret";
    const auto check = [&] {
        fs::path out;
        std::string why, body;
        CHECK(valid_content_root(root.wstring(), "page-acme-shop", {"acme-shop"}, work / "own", out, why) && out == root);
        if (!why.empty())
            std::printf("  refused: %s\n", why.c_str());
        CHECK(!valid_content_root(root.wstring(), "page-acme-shop", {"acme-shop"}, work, out, why) && why.find("own folder") != why.npos);
        CHECK(!valid_content_root((work / "none").wstring(), "page-acme-shop", {"acme-shop"}, work / "own", out, why) &&
              why == "not a folder: Windows error 2");
        CHECK(!valid_content_root(root.wstring(), "page-acme-shop", {"acme-bank"}, work / "own", out, why) &&
              why == "no folder for resource acme-bank: Windows error 2");
        CHECK(read_page_file(page, "index.html", 100, body) == PageRead::ok && body == "<p>shop</p>");
        CHECK(read_page_file(page, "img/a.svg", 100, body) == PageRead::ok && body == "<svg/>");
        CHECK(read_page_file(page, "index.html", 5, body) == PageRead::too_large);
        CHECK(read_page_file(page, "none.html", 100, body) == PageRead::not_found);
        CHECK(read_page_file(page, "img", 100, body) == PageRead::not_found);
        CHECK(read_page_file(page, "../../secret.txt", 100, body) == PageRead::outside);
    };
    check();
    {
        const NoMountManager user;
        CHECK(user.on());
        const auto canon = fs::canonical(page, ec);
        std::printf("  without the mount manager std::filesystem::canonical says: %d\n", ec.value());
        CHECK(ec.value() == ERROR_ACCESS_DENIED); // else this test shows nothing
        check();
    }
    CHECK(name_within(L"\\Device\\X\\a\\b", L"\\Device\\X\\A") && !name_within(L"\\Device\\X\\ab", L"\\Device\\X\\a"));
    // A junction: never as the root, and what it leads to is outside the page.
    const std::wstring mk = L"cmd /c mklink /J \"" + (page / "away").wstring() + L"\" \"" + work.wstring() + L"\" >nul";
    if (_wsystem(mk.c_str()) == 0) {
        std::string body, why;
        fs::path out;
        CHECK(read_page_file(page, "away/secret.txt", 100, body) == PageRead::outside);
        CHECK(!valid_content_root((page / "away").wstring(), "page-x", {"root"}, work / "own", out, why) && why == "not a folder: a link");
        RemoveDirectoryW((page / "away").c_str());
    }
    fs::remove_all(work, ec);
}

int main() {
    struct T {
        const char* name;
        void (*fn)();
    };
    const T tests[] = {{"scope_matching", test_scope_matching}, {"manifests", test_manifests},
                       {"method_table", test_method_table}, {"c012_placement", test_c012_placement},
                       {"c012_method_merge", test_c012_method_merge}, {"gamepad", test_gamepad},
                       {"pad_chord", test_pad_chord}, {"present_rule", test_present_rule},
                       {"layered_pixels", test_layered_pixels}, {"describe_display", test_describe_display},
                       {"page_files", test_page_files}};
    int failed = 0;
    for (auto& t : tests) {
        const int before = g_failures;
        t.fn();
        std::printf("%s %s\n", g_failures == before ? "PASS" : "FAIL", t.name);
        failed += g_failures != before;
    }
    std::printf("%d checks, %d failed, %d test(s) failed\n", g_checks, g_failures, failed);
    return g_failures == 0 ? 0 : 1;
}
