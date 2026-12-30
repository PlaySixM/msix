// End-to-end native UI demonstration: SynthApp + the application-side UI bridge + msix_ui:
// the real CEF UI host (msix_cef_ui_host, built from the pinned msix_ui), through the runtime ABI
// only (topology T1). Real browser-rendered interfaces, transparent composition, mouse and
// keyboard, a character creator that drives SynthApp's character model, an inventory and a bank,
// opening and closing, and UI-process recovery.
//
// Isolation (C003): every UI host runs in its own AppContainer, on a private desktop, in a job.
// Two trust domains, two UI hosts: "menus" (character, inventory, bank) and "hud". Only
// first-party resources are loaded; no community content.
//
// consumer-args (comma separated):
//   host=<absolute path to msix_cef_ui_host.exe>   required
//   script                 automated scenario with checks (prints "[c004] PASS/FAIL ..."), then idles
//   shots=<absolute dir>   PNG screenshots of the composited frame at each milestone
//   pace                   16 ms per frame (headless SynthApp otherwise runs flat out)
// Keys (game-owned, never sent to pages): F2 character, F3 inventory, F4 bank, F5 HUD on/off,
// F9 kill the menus UI host (recovery demonstration). Esc returns keyboard focus to the game.
#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/sdk/consumer.hpp"
#include "msix/runtime/ui_bridge/bridge.hpp"
#include "ui_game.hpp"

#include <d3d11.h>
#include <tlhelp32.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

using namespace msix::rt;
using Microsoft::WRL::ComPtr;
namespace gm = msix::rt::gameplay;

namespace {

using Clock = std::chrono::steady_clock;

const char* cursor_name(std::uint32_t c) {
    switch (c) {
    case ui::kGameCursor: return "game";
    case MSIX_UI_IPC_CURSOR_POINTER: return "pointer";
    case MSIX_UI_IPC_CURSOR_HAND: return "hand";
    case MSIX_UI_IPC_CURSOR_IBEAM: return "ibeam";
    default: return "other";
    }
}

msix_rt_input_event ev(std::uint32_t kind, int x = 0, int y = 0, std::uint32_t vk = 0) {
    msix_rt_input_event e{};
    e.struct_size = sizeof(e);
    e.kind = kind;
    e.x = x;
    e.y = y;
    e.virtual_key = vk;
    if (kind == MSIX_RT_INPUT_MOUSE_DOWN || kind == MSIX_RT_INPUT_MOUSE_UP)
        e.button = MSIX_RT_BUTTON_LEFT;
    return e;
}

// Writes the render target (BGRA8/RGBA8) as a PNG with WIC.
bool save_png(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, const std::wstring& path) {
    ComPtr<ID3D11Resource> res;
    rtv->GetResource(&res);
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(res.As(&tex)))
        return false;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st)))
        return false;
    ctx->CopyResource(st.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    std::vector<std::uint8_t> px(static_cast<std::size_t>(d.Width) * d.Height * 4);
    for (UINT y = 0; y < d.Height; ++y) {
        const auto* src = static_cast<const std::uint8_t*>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch;
        auto* dst = px.data() + static_cast<std::size_t>(y) * d.Width * 4;
        for (UINT x = 0; x < d.Width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + (rgba ? 2 : 0)];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + (rgba ? 0 : 2)];
            dst[x * 4 + 3] = 255; // the back buffer is opaque
        }
    }
    ctx->Unmap(st.Get(), 0);
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICStream> s;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fr;
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
             SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
             SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
             SUCCEEDED(enc->Initialize(s.Get(), WICBitmapEncoderNoCache)) &&
             SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) &&
             SUCCEEDED(fr->SetSize(d.Width, d.Height)) && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
             SUCCEEDED(fr->WritePixels(d.Height, d.Width * 4, static_cast<UINT>(px.size()), px.data())) &&
             SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return ok;
}

// All processes descending from `root` (the UI host and the CEF processes it started).
std::vector<DWORD> process_tree(DWORD root) {
    std::vector<DWORD> out{root};
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return out;
    std::vector<std::pair<DWORD, DWORD>> all; // pid, parent
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        all.emplace_back(pe.th32ProcessID, pe.th32ParentProcessID);
    CloseHandle(snap);
    for (bool grew = true; grew;) {
        grew = false;
        for (auto& [pid, parent] : all)
            if (std::find(out.begin(), out.end(), parent) != out.end() && std::find(out.begin(), out.end(), pid) == out.end()) {
                out.push_back(pid);
                grew = true;
            }
    }
    return out;
}

struct Domain {
    std::string name;
    std::wstring container;
    std::wstring resources;
    std::unique_ptr<ui::UiBridge> bridge;
    std::map<std::string, ui::ViewId> open;   // resource -> view
    std::map<ui::ViewId, std::string> names;  // view -> resource
    std::set<ui::ViewId> ready;
    bool host_ready = false;
    int sessions = 0;
};

class Demo final : public ConsumerCallbacks, public InputHandler, public RenderHandler {
public:
    Status attach(msix_rt_provider_open_fn open, std::string_view args) {
        for (std::size_t p = 0; p <= args.size();) {
            const std::size_t e = std::min(args.find(',', p), args.size());
            const std::string kv(args.substr(p, e - p));
            if (kv.rfind("host=", 0) == 0)
                host_ = std::filesystem::path(kv.substr(5));
            else if (kv.rfind("shots=", 0) == 0)
                shots_ = std::filesystem::path(kv.substr(6));
            else if (kv == "script")
                script_ = true;
            else if (kv == "keep")
                keep_ = true;
            else if (kv == "pace")
                pace_ = true;
            p = e + 1;
        }
        if (host_.empty() || !host_.is_absolute())
            return Status(Errc::invalid_argument, "cef demo: host=<absolute path to msix_cef_ui_host.exe> is required");
        if (!shots_.empty())
            std::filesystem::create_directories(shots_);

        OpenOptions o;
        o.consumer_name = "msix.c004-demo";
        auto p = Provider::open(open, o);
        if (!p)
            return p.status();
        provider_ = std::move(*p);
        auto remote = provider_.remote_entities();
        if (!remote)
            return remote.status();
        remote_ = std::move(*remote);
        if (auto c = provider_.query(MSIX_RT_CAP_CHARACTER, 1, sizeof(msix_rt_character_api)))
            chr_ = static_cast<const msix_rt_character_api*>(*c);
        if (!chr_)
            return Status(Errc::unsupported, "cef demo: needs msix.character");
        if (auto st = provider_.start(*this); !st)
            return st;
        auto in = provider_.input_events();
        auto rd = provider_.render_d3d11();
        if (!in || !rd)
            return Status(Errc::unsupported, "cef demo: needs msix.input.events and msix.render.d3d11");
        input_ = std::move(*in);
        render_ = std::move(*rd);
        auto ir = input_.register_handler(*this);
        auto rr = render_.register_handler(*this);
        if (!ir || !rr)
            return Status(Errc::internal, "cef demo: sink registration");
        input_reg_ = std::move(*ir);
        render_reg_ = std::move(*rr);

        // The game's character service validates against SynthApp's real catalogue.
        auto cat = gm::read_catalogue(chr_, nullptr);
        if (!cat)
            return cat.status();
        game_.catalogue = std::move(*cat);
        for (auto& pr : gm::check_binding(game_.binding, game_.catalogue))
            say("binding note: " + pr.archetype + " " + pr.role + ": " + pr.problem);
        say("character capabilities: " + game_.capabilities());
        game_.on_appearance = [this](const gm::AppearanceTranslation& t) { apply_look(t); };

        // Two trust domains, two UI hosts, two AppContainers.
        domains_[0] = {"menus", L"msix.synthapp.ui.menus", L"character,inventory,bank", nullptr, {}, {}, {}, false, 0};
        domains_[1] = {"hud", L"msix.synthapp.ui.hud", L"hud", nullptr, {}, {}, {}, false, 0};
        for (auto& d : domains_) {
            // Development stand-in for the installer: the container may read and execute the UI
            // host's own folder, nothing else.
            if (auto g = ui::grant_appcontainer_read_execute(host_.parent_path(), d.container); !g.ok())
                return g;
            ui::BridgeConfig c;
            c.host_executable = host_;
            c.host_arguments = L"--domain " + std::wstring(d.name.begin(), d.name.end()) + L" --resources " + d.resources;
            c.container_name = d.container;
            c.handshake_timeout_ms = 30000; // CEF start-up inside the container
            c.max_starts_per_minute = 5;
            d.bridge = std::make_unique<ui::UiBridge>(c);
        }
        say("attached: real CEF UI hosts (msix_ui, pinned), AppContainer + private desktop + job");
        return {};
    }

    void detach() {
        for (auto& d : domains_)
            if (d.bridge)
                d.bridge->stop();
        render_reg_.reset();
        input_reg_.reset();
        if (showcase_.world != 0 && remote_.holds(showcase_))
            (void)remote_.retire(showcase_);
        std::printf("[c004] summary passes=%d failures=%d calls=%d refused=%d looks_applied=%d menus_sessions=%d "
                    "hud_sessions=%d cash=%lld bank=%lld\n",
                    passes_, failures_, game_.calls, game_.refused, looks_applied_, domains_[0].sessions,
                    domains_[1].sessions, static_cast<long long>(game_.cash()), static_cast<long long>(game_.bank()));
        for (auto& d : domains_)
            d.bridge.reset();
        provider_.shutdown();
        remote_ = RemoteEntities{};
        input_ = InputEvents{};
        render_ = RenderD3D11{};
        for (auto& d : domains_)
            if (!keep_) // keep: leave the profiles (and the UI hosts' logs in AC\Temp) for diagnosis
                (void)ui::delete_appcontainer(d.container);
    }

    // ---- [presentation] ----
    void on_frame(const msix_rt_frame_info& f) override {
        frame_ = f.frame_index;
        if (f.world != 0 && showcase_.world == 0) {
            msix_rt_pose pose{};
            pose.position = {2, 0, 3};
            pose.orientation = quat_from_heading(180);
            if (auto h = remote_.create("synth.citizen", pose))
                showcase_ = *h;
        }
        if (!started_ && luid_known_ && width_ > 1) {
            started_ = true;
            const std::uint64_t bits = luid_bits_;
            const LUID l{static_cast<DWORD>(bits), static_cast<LONG>(bits >> 32)};
            for (auto& d : domains_)
                if (auto st = d.bridge->start(l, width_, height_, 1.f); !st)
                    say(d.name + " UI host start failed: " + st.message());
        }
        for (auto& d : domains_)
            drain(d);
        if (f.frame_index % 90 == 0 && domains_[1].open.count("hud")) { // live HUD: status every 1.5 s
            game_.status_tick(static_cast<int>(f.frame_index / 90) * 15, 8 * 60 + static_cast<int>(f.frame_index / 90));
            broadcast();
        }
        if (script_)
            step();
        std::uint32_t cap = 0;
        for (auto& d : domains_)
            cap |= d.bridge->desired_capture();
        if (cap != capture_) {
            capture_ = cap;
            (void)input_.set_capture(cap);
        }
        if (pace_ && !script_done_)
            Sleep(16);
    }

    // ---- [render] ----
    void on_device_event(std::uint32_t ev_, void* device, std::uint32_t w, std::uint32_t h, std::uint32_t) override {
        if (ev_ == MSIX_RT_DEVICE_CREATED) {
            auto* d = static_cast<ID3D11Device*>(device);
            for (auto& dm : domains_)
                dm.bridge->on_device_created(d);
            const LUID l = ui::adapter_luid(d);
            luid_bits_ = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(l.HighPart)) << 32) | l.LowPart;
            luid_known_ = true;
            if (w > 1 && h > 1) {
                width_ = w;
                height_ = h;
            }
        } else if (ev_ == MSIX_RT_DEVICE_LOST || ev_ == MSIX_RT_DEVICE_DETACHED) {
            for (auto& dm : domains_)
                dm.bridge->on_device_lost();
        }
    }
    void on_overlay(const msix_rt_d3d11_frame& f) override {
        width_ = f.width;
        height_ = f.height;
        auto* ctx = static_cast<ID3D11DeviceContext*>(f.context);
        auto* rtv = static_cast<ID3D11RenderTargetView*>(f.render_target);
        domains_[1].bridge->render(ctx, rtv, f.width, f.height); // HUD below
        domains_[0].bridge->render(ctx, rtv, f.width, f.height); // menus above
        if (!shot_.empty()) {
            const std::string name = shot_;
            shot_.clear();
            if (!shots_.empty()) {
                const auto path = shots_ / (name + ".png");
                say(std::string(save_png(static_cast<ID3D11Device*>(f.device), ctx, rtv, path.wstring()) ? "screenshot " : "screenshot FAILED ") +
                    path.string());
            }
        }
        if (probe_) { // pixel checks for the scripted run
            probe_(static_cast<ID3D11Device*>(f.device), ctx, rtv);
            probe_ = nullptr;
        }
    }

    // ---- [input] ----
    std::uint32_t on_input(const msix_rt_input_event& e) override {
        if (e.kind == MSIX_RT_INPUT_KEY_DOWN || e.kind == MSIX_RT_INPUT_KEY_UP) {
            const std::uint32_t vk = e.virtual_key;
            if (vk == VK_F2 || vk == VK_F3 || vk == VK_F4 || vk == VK_F5 || vk == VK_F9) {
                if (e.kind == MSIX_RT_INPUT_KEY_DOWN && !(e.flags & MSIX_RT_INPUT_FLAG_REPEAT))
                    game_key(vk);
                return MSIX_RT_INPUT_CONSUMED; // game-owned keys never reach a page
            }
        }
        if (domains_[0].bridge->route_input(e))
            return MSIX_RT_INPUT_CONSUMED;
        return domains_[1].bridge->route_input(e) ? MSIX_RT_INPUT_CONSUMED : MSIX_RT_INPUT_PASS;
    }

private:
    void say(const std::string& s) { std::printf("[c004] %s\n", s.c_str()); }
    void check(bool ok, const std::string& what) {
        (ok ? passes_ : failures_) += 1;
        say(std::string(ok ? "PASS " : "FAIL ") + what);
    }

    // ---- views ----
    ui::ViewLayout layout_for(const std::string& r) const {
        ui::ViewLayout l;
        const int w = static_cast<int>(width_), h = static_cast<int>(height_);
        auto box = [&](int bw, int bh, int x, int y) {
            bw = std::min(bw, w - 20);
            bh = std::min(bh, h - 20);
            l.bounds = {std::clamp(x, 10, w - bw - 10), std::clamp(y, 10, h - bh - 10), bw, bh};
        };
        if (r == "character")
            box(1000, 660, (w - 1000) / 2, (h - 660) / 2);
        else if (r == "bank" || r == "inventory") // the panel size msix_ui's own demo uses
            box(980, 620, (w - 980) / 2, (h - 620) / 2);
        else
            box(w, h, 0, 0);
        l.z = r == "character" ? 3 : 2;
        l.flags = MSIX_UI_IPC_VIEW_VISIBLE | MSIX_UI_IPC_VIEW_TRANSPARENT | (r == "hud" ? 0u : MSIX_UI_IPC_VIEW_INPUT);
        return l;
    }
    Domain& domain_of(const std::string& r) { return r == "hud" ? domains_[1] : domains_[0]; }
    void toggle(const std::string& r) {
        Domain& d = domain_of(r);
        if (auto it = d.open.find(r); it != d.open.end()) {
            (void)d.bridge->close_view(it->second);
            say("closed " + r + " (by the game)");
            return;
        }
        ui::ViewSpec s;
        s.resource_id = r;
        s.view_name = "main";
        s.layout = layout_for(r);
        auto id = d.bridge->open_view(s);
        if (!id) {
            say("open " + r + " failed: " + id.status().message());
            return;
        }
        d.open[r] = *id;
        d.names[*id] = r;
        say("opened " + r);
    }
    void game_key(std::uint32_t vk) {
        if (vk == VK_F2)
            toggle("character");
        else if (vk == VK_F3)
            toggle("inventory");
        else if (vk == VK_F4)
            toggle("bank");
        else if (vk == VK_F5)
            toggle("hud");
        else if (vk == VK_F9)
            kill_host(domains_[0]);
    }
    void kill_host(Domain& d) {
        if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, d.bridge->host_pid())) {
            say("killing the " + d.name + " UI host (recovery demonstration)");
            TerminateProcess(h, 7);
            CloseHandle(h);
        }
    }

    // ---- bridge events ----
    void drain(Domain& d) {
        events_.clear();
        d.bridge->pump(events_);
        for (auto& e : events_) {
            using K = ui::Event::Kind;
            const std::string rname = d.names.count(e.view) ? d.names[e.view] : "?";
            switch (e.kind) {
            case K::host_ready:
                d.host_ready = true;
                ++d.sessions;
                say(d.name + " UI host ready: " + e.text);
                if (d.name == "hud" && !d.open.count("hud"))
                    toggle("hud");
                break;
            case K::host_lost:
                d.host_ready = false;
                d.ready.clear();
                say(d.name + " UI host lost: " + e.text);
                break;
            case K::host_gave_up: say(d.name + " UI host gave up"); break;
            case K::view_state:
                if (e.state == ui::ViewState::ready) {
                    d.ready.insert(e.view);
                    say("view ready: " + rname);
                } else if (e.state == ui::ViewState::closed) {
                    d.ready.erase(e.view);
                    if (d.names.count(e.view)) {
                        say("view closed: " + rname);
                        d.open.erase(rname);
                        d.names.erase(e.view);
                    }
                } else if (e.state == ui::ViewState::failed) {
                    say("view failed: " + rname);
                } else if (e.state == ui::ViewState::crashed) {
                    say("view crashed (CEF recovers it): " + rname);
                }
                break;
            case K::bridge_message: {
                const auto reply = game_.handle(e.text);
                if (reply) {
                    (void)d.bridge->send_bridge(e.view, *reply);
                    say("call from " + rname + ": " + game_.log.back());
                    broadcast();
                }
                break;
            }
            case K::focus_request:
                (void)d.bridge->set_focus(e.view); // first-party menus may take focus
                break;
            case K::focus_changed: say("focus -> " + (e.view ? rname : std::string("game"))); break;
            case K::cursor_changed: last_cursor_ = e.code; break;
            case K::error: say(d.name + " UI host error " + std::to_string(e.code) + ": " + e.text); break;
            }
        }
    }
    // Game events go to every open view; each page's permissions decide what it receives.
    void broadcast() {
        for (auto& ge : game_.events) {
            std::string m = "{\"t\":\"event\",\"name\":";
            json::quote(m, ge.name);
            m += ",\"data\":" + ge.data + ",\"script\":" + (ge.script ? "true" : "false") + "}";
            for (auto& d : domains_)
                for (auto& [r, id] : d.open)
                    (void)d.bridge->send_bridge(id, m);
        }
        game_.events.clear();
    }
    void apply_look(const gm::AppearanceTranslation& t) {
        if (showcase_.world == 0)
            return;
        const auto v = t.abi();
        msix_rt_appearance_issue issues[16]{};
        std::uint32_t n = 0;
        const msix_rt_result r = chr_->apply_appearance(chr_->self, showcase_, MSIX_RT_APPLY_ATOMIC, v.data(),
                                                        static_cast<std::uint32_t>(v.size()), issues, 16,
                                                        sizeof(msix_rt_appearance_issue), &n);
        if (succeeded(r)) {
            ++looks_applied_;
            say("SynthApp character synth.citizen now wears the new look (" + std::to_string(v.size()) + " values)");
        } else {
            say("apply_appearance " + std::string(result_name(r)) + (n ? " at " + t.path_of(issues[0].index) : ""));
        }
    }

    // ---- scripted scenario --------------------------------------------------------------
    // Each step waits for its condition (wall clock) and fails after its timeout.
    struct Scan {
        ui::ViewLayout box;
        int x = 0, y = 0, step = 24, wait = 0;
        std::vector<std::pair<int, int>> hands, beams;
        bool done = false;
    };
    using Step = std::function<bool()>; // true = done (advance)
    std::vector<std::pair<std::string, Step>> plan_;
    std::size_t at_ = 0;
    Clock::time_point step_start_{};
    double step_timeout_s_ = 90;
    Scan scan_;
    std::vector<msix_rt_input_event> keys_;
    std::size_t log_seen_ = 0;
    std::int64_t cash_before_ = 0;

    bool called(const std::string& line) {
        for (std::size_t i = 0; i < game_.log.size(); ++i)
            if (game_.log[i] == line)
                return true;
        return false;
    }
    bool view_ready(const std::string& r) {
        Domain& d = domain_of(r);
        auto it = d.open.find(r);
        if (it == d.open.end() || !d.ready.count(it->second))
            return false;
        for (auto& vi : d.bridge->views())
            if (vi.id == it->second)
                return vi.shown_seq >= 1;
        return false;
    }
    ui::ViewLayout box_of(const std::string& r) {
        Domain& d = domain_of(r);
        for (auto& vi : d.bridge->views())
            if (d.open.count(r) && vi.id == d.open[r])
                return vi.layout;
        return {};
    }
    // Moves the pointer over a grid of the view, two frames per point, recording which points
    // the page reports as clickable (hand) and as text fields (I-beam).
    bool scan_step() {
        Scan& s = scan_;
        if (s.done)
            return true;
        if (s.wait > 0) {
            --s.wait;
            return false;
        }
        const auto& b = s.box.bounds;
        if (s.x != 0 || s.y != 0) {
            const std::uint32_t c = domains_[0].bridge->cursor();
            if (c == MSIX_UI_IPC_CURSOR_HAND)
                s.hands.emplace_back(s.x, s.y);
            else if (c == MSIX_UI_IPC_CURSOR_IBEAM)
                s.beams.emplace_back(s.x, s.y);
            s.x += s.step;
            if (s.x >= b.x + b.width) {
                s.x = b.x + s.step / 2;
                s.y += s.step;
            }
        } else {
            s.x = b.x + s.step / 2;
            s.y = b.y + s.step / 2;
        }
        if (s.y >= b.y + b.height) {
            s.done = true;
            return true;
        }
        domains_[0].bridge->route_input(ev(MSIX_RT_INPUT_MOUSE_MOVE, s.x, s.y));
        s.wait = 2;
        return false;
    }
    void start_scan(const std::string& r, int step) {
        scan_ = {};
        scan_.box = box_of(r);
        scan_.step = step;
    }
    void click(int x, int y) {
        auto& b = *domains_[0].bridge;
        b.route_input(ev(MSIX_RT_INPUT_MOUSE_MOVE, x, y));
        b.route_input(ev(MSIX_RT_INPUT_MOUSE_DOWN, x, y));
        b.route_input(ev(MSIX_RT_INPUT_MOUSE_UP, x, y));
    }
    void type(const std::string& text) {
        for (char ch : text) {
            const std::uint32_t vk = static_cast<std::uint32_t>(std::toupper(static_cast<unsigned char>(ch)));
            keys_.push_back(ev(MSIX_RT_INPUT_KEY_DOWN, 0, 0, vk));
            msix_rt_input_event t = ev(MSIX_RT_INPUT_TEXT);
            typed_.push_back(std::string(1, ch));
            t.text = {nullptr, 0}; // filled when sent (keeps the string alive)
            keys_.push_back(t);
            keys_.push_back(ev(MSIX_RT_INPUT_KEY_UP, 0, 0, vk));
        }
    }
    void key(std::uint32_t vk, const char* text = nullptr) {
        keys_.push_back(ev(MSIX_RT_INPUT_KEY_DOWN, 0, 0, vk));
        if (text) {
            typed_.push_back(text);
            keys_.push_back(ev(MSIX_RT_INPUT_TEXT));
        }
        keys_.push_back(ev(MSIX_RT_INPUT_KEY_UP, 0, 0, vk));
    }
    std::vector<std::string> typed_;
    std::size_t typed_at_ = 0;
    bool send_keys() { // one event per frame, so the page sees real keystroke timing
        if (keys_.empty())
            return true;
        msix_rt_input_event e = keys_.front();
        keys_.erase(keys_.begin());
        std::string text;
        if (e.kind == MSIX_RT_INPUT_TEXT) {
            text = typed_[typed_at_++];
            e.text = {text.data(), text.size()};
        }
        domains_[0].bridge->route_input(e);
        return keys_.empty();
    }
    int wait_frames_ = 0;
    bool wait(int frames) {
        if (wait_frames_ == 0)
            wait_frames_ = frames;
        return --wait_frames_ == 0;
    }

    void build_plan() {
        auto& P = plan_;
        P.push_back({"both UI hosts ready inside their AppContainers", [this] {
                         return domains_[0].host_ready && domains_[1].host_ready;
                     }});
        P.push_back({"isolation: every CEF process in the AppContainer, none on the user's desktop", [this] {
                         if (!wait(60)) // let CEF start its GPU and renderer processes
                             return false;
                         for (auto& d : domains_) {
                             const auto pids = process_tree(d.bridge->host_pid());
                             int contained = 0;
                             for (DWORD pid : pids)
                                 if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                                     auto t = ui::token_facts(h);
                                     contained += t && t->appcontainer && t->integrity_rid == SECURITY_MANDATORY_LOW_RID;
                                     CloseHandle(h);
                                 }
                             struct Ctx {
                                 const std::vector<DWORD>* pids;
                                 int windows;
                             } c{&pids, 0};
                             EnumWindows([](HWND w, LPARAM lp) -> BOOL {
                                 auto* x = reinterpret_cast<Ctx*>(lp);
                                 DWORD pid = 0;
                                 GetWindowThreadProcessId(w, &pid);
                                 x->windows += std::find(x->pids->begin(), x->pids->end(), pid) != x->pids->end();
                                 return TRUE;
                             }, reinterpret_cast<LPARAM>(&c));
                             check(contained == static_cast<int>(pids.size()) && pids.size() >= 3 && c.windows == 0,
                                   d.name + ": " + std::to_string(pids.size()) + " processes, " + std::to_string(contained) +
                                       " in the AppContainer at Low integrity, " + std::to_string(c.windows) +
                                       " windows on the user's desktop");
                         }
                         return true;
                     }});
        P.push_back({"HUD rendered by CEF, composited with transparency", [this] {
                         if (!view_ready("hud") || !called("hud.snapshot ok"))
                             return false;
                         if (!probing_) {
                             probing_ = true;
                             probe_ = [this](ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv) {
                                 int ui = 0, sky = 0;
                                 read_pixels(dev, ctx, rtv, [&](std::uint32_t px) {
                                     const int r = (px >> 16) & 0xFF, g = (px >> 8) & 0xFF, b = px & 0xFF;
                                     const bool is_sky = std::abs(r - 89) <= 2 && std::abs(g - 140) <= 2 && std::abs(b - 204) <= 2;
                                     (is_sky ? sky : ui) += 1;
                                 });
                                 probe_result_ = {ui, sky};
                             };
                             shot_ = "01_hud";
                             return false;
                         }
                         if (probe_)
                             return false;
                         probing_ = false;
                         check(probe_result_.first > 500 && probe_result_.second > 10000,
                               "HUD: " + std::to_string(probe_result_.first) + " pixels drawn by the page, " +
                                   std::to_string(probe_result_.second) + " showing the game through it (transparent)");
                         return true;
                     }});
        P.push_back({"open the bank (game key)", [this] {
                         toggle("bank");
                         return true;
                     }});
        P.push_back({"bank page loaded its summary from the game", [this] {
                         return view_ready("bank") && called("bank.summary ok");
                     }});
        P.push_back({"mouse: find the bank's controls by the cursor the page reports", [this] {
                         if (scan_.box.bounds.width <= 1 && !scan_.done)
                             start_scan("bank", 28);
                         if (!scan_step())
                             return false;
                         check(!scan_.hands.empty() && !scan_.beams.empty(),
                               "mouse reaches the page: " + std::to_string(scan_.hands.size()) + " points show a hand, " +
                                   std::to_string(scan_.beams.size()) + " an I-beam");
                         return true;
                     }});
        P.push_back({"keyboard: type an amount, Tab to Deposit, Enter", [this] {
                         if (keys_.empty() && typed_at_ == 0) {
                             cash_before_ = game_.cash();
                             const auto [x, y] = scan_.beams.front(); // the first text field: the amount
                             click(x, y);
                             type("123");
                             for (int i = 0; i < 5; ++i) // past the four quick-amount buttons to Deposit
                                 key(VK_TAB);
                             key(VK_RETURN, "\r");
                         }
                         return send_keys();
                     }});
        P.push_back({"the deposit reached the game", [this] {
                         if (!called("bank.deposit ok"))
                             return false;
                         check(game_.cash() == cash_before_ - 123,
                               "keyboard: typed 123, Tab x5, Enter -> bank.deposit; cash " + std::to_string(cash_before_) +
                                   " -> " + std::to_string(game_.cash()));
                         shot_ = "02_bank";
                         return true;
                     }});
        P.push_back({"close the bank from the page (its close button)", [this] {
                         if (!wait(30))
                             return false;
                         // The close button: the top-most clickable point, right-most on that row.
                         std::pair<int, int> best{-1, 1 << 30};
                         for (auto& h : scan_.hands)
                             if (h.second < best.second || (h.second == best.second && h.first > best.first))
                                 best = h;
                         click(best.first, best.second);
                         return true;
                     }});
        P.push_back({"bank closed", [this] {
                         if (domains_[0].open.count("bank"))
                             return false;
                         check(true, "UI closed by the page (msix.ui.close) and the game was told");
                         return true;
                     }});
        P.push_back({"open the inventory (game key)", [this] {
                         toggle("inventory");
                         return true;
                     }});
        P.push_back({"inventory loaded from the game", [this] {
                         if (!view_ready("inventory") || !called("inventory.list ok"))
                             return false;
                         if (!wait(20))
                             return false;
                         shot_ = "03_inventory";
                         check(true, "inventory rendered from the game's items");
                         return true;
                     }});
        P.push_back({"close the inventory (game key)", [this] {
                         toggle("inventory");
                         return true;
                     }});
        P.push_back({"inventory closed", [this] { return !domains_[0].open.count("inventory"); }});
        P.push_back({"open the character creator (game key)", [this] {
                         toggle("character");
                         return true;
                     }});
        P.push_back({"creator loaded SynthApp's capabilities", [this] {
                         return view_ready("character") && called("characters.capabilities ok") &&
                                called("characters.list ok");
                     }});
        P.push_back({"find the name fields and buttons", [this] {
                         if (!wait(30))
                             return false;
                         start_scan("character", 28);
                         step_timeout_s_ = 180; // about 850 points, three frames each
                         return true;
                     }});
        P.push_back({"scan the creator", [this] { return scan_step(); }});
        P.push_back({"type a name", [this] {
                         if (keys_.empty() && !typing_name_) {
                             typing_name_ = true;
                             if (scan_.beams.empty()) {
                                 check(false, "creator: no text field found");
                                 return true;
                             }
                             // First name: the left-most I-beam on the top row of fields.
                             std::sort(scan_.beams.begin(), scan_.beams.end(),
                                       [](auto& a, auto& b) { return a.second != b.second ? a.second < b.second : a.first < b.first; });
                             const auto first = scan_.beams.front();
                             std::pair<int, int> last = first;
                             for (auto& b : scan_.beams)
                                 if (std::abs(b.second - first.second) <= 20 && b.first > last.first + 60)
                                     last = b;
                             click(first.first, first.second);
                             type("Ava");
                             pending_click_ = last;
                         }
                         if (!send_keys())
                             return false;
                         if (pending_click_.first >= 0) {
                             click(pending_click_.first, pending_click_.second);
                             pending_click_ = {-1, -1};
                             type("Lindqvist");
                             return false;
                         }
                         return true;
                     }});
        P.push_back({"screenshot the creator", [this] {
                         if (!wait(30))
                             return false;
                         shot_ = "04_character_creator";
                         return true;
                     }});
        P.push_back({"click Create character", [this] {
                         if (!wait(10))
                             return false;
                         // The page's primary action: the lowest clickable row, right-most point.
                         std::pair<int, int> best{-1, -1};
                         for (auto& h : scan_.hands)
                             if (h.second > best.second || (h.second == best.second && h.first > best.first))
                                 best = h;
                         click(best.first, best.second);
                         return true;
                     }});
        P.push_back({"the character was created through the page", [this] {
                         if (!called("characters.create ok") || !called("characters.select ok"))
                             return false;
                         check(looks_applied_ >= 1, "character creator: characters.create + select; the look was "
                                                    "validated by the C003 mapping and applied to SynthApp (" +
                                                        std::to_string(looks_applied_) + ")");
                         return true;
                     }});
        P.push_back({"screenshot the result", [this] {
                         if (!wait(40))
                             return false;
                         shot_ = "05_character_created";
                         return true;
                     }});
        P.push_back({"recovery: kill the menus UI host", [this] {
                         sessions_before_ = domains_[0].sessions;
                         kill_host(domains_[0]);
                         return true;
                     }});
        P.push_back({"the menus UI host is restarted and the creator reopened", [this] {
                         if (domains_[0].sessions <= sessions_before_ || !view_ready("character"))
                             return false;
                         if (!wait(40))
                             return false;
                         shot_ = "06_recovered";
                         check(domains_[1].host_ready,
                               "recovery: menus UI host restarted (session " + std::to_string(domains_[0].sessions) +
                                   "), character view reopened; the HUD host was not affected");
                         return true;
                     }});
    }
    bool probing_ = false, typing_name_ = false;
    std::pair<int, int> pending_click_{-1, -1}, probe_result_{0, 0};
    int sessions_before_ = 0;
    std::function<void(ID3D11Device*, ID3D11DeviceContext*, ID3D11RenderTargetView*)> probe_;

    static void read_pixels(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv,
                            const std::function<void(std::uint32_t)>& each) {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(res.As(&tex)))
            return;
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        d.BindFlags = 0;
        d.MiscFlags = 0;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &st)))
            return;
        ctx->CopyResource(st.Get(), tex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return;
        for (UINT y = 0; y < d.Height; y += 2)
            for (UINT x = 0; x < d.Width; x += 2)
                each(*reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch + x * 4));
        ctx->Unmap(st.Get(), 0);
    }

    void step() {
        if (script_done_)
            return;
        if (plan_.empty()) {
            build_plan();
            step_start_ = Clock::now();
        }
        if (at_ >= plan_.size()) {
            script_done_ = true;
            say(std::string("scenario complete: ") + (failures_ == 0 ? "all checks passed" : "FAILURES"));
            return;
        }
        if (plan_[at_].second()) {
            ++at_;
            step_start_ = Clock::now();
            wait_frames_ = 0;
            if (plan_[at_ - 1].first != "find the name fields and buttons")
                step_timeout_s_ = 90;
        } else if (std::chrono::duration<double>(Clock::now() - step_start_).count() > step_timeout_s_) {
            check(false, "timed out: " + plan_[at_].first);
            script_done_ = true;
        }
    }

    Provider provider_;
    RemoteEntities remote_;
    InputEvents input_;
    RenderD3D11 render_;
    SinkRegistration input_reg_, render_reg_;
    const msix_rt_character_api* chr_ = nullptr;
    synthapp_ui::Game game_;
    Domain domains_[2];
    std::vector<ui::Event> events_;
    std::filesystem::path host_, shots_;
    bool script_ = false, pace_ = false, keep_ = false, started_ = false, script_done_ = false;
    std::atomic<bool> luid_known_{false};
    std::atomic<std::uint64_t> luid_bits_{0};
    std::atomic<std::uint32_t> width_{1}, height_{1};
    std::uint32_t capture_ = 0, last_cursor_ = ui::kGameCursor;
    std::uint64_t frame_ = 0;
    msix_rt_entity_handle showcase_{};
    std::string shot_;
    int passes_ = 0, failures_ = 0, looks_applied_ = 0;
};

} // namespace

MSIX_RT_EXTERN_C __declspec(dllexport) msix_rt_result MSIX_RT_CALL
msix_rt_consumer_attach(const msix_rt_attach_info* info, void** out_session) MSIX_RT_NOEXCEPT {
    try {
        if (!info || !out_session || info->struct_size < sizeof(msix_rt_attach_info) || !info->open)
            return MSIX_RT_E_INVALID_ARGUMENT;
        auto demo = std::make_unique<Demo>();
        const Status st = demo->attach(info->open, to_view(info->args));
        if (!st) {
            std::printf("[c004] attach failed: %s\n", st.message().c_str());
            demo->detach();
            return st.code();
        }
        *out_session = demo.release();
        return MSIX_RT_OK;
    } catch (...) {
        return MSIX_RT_E_INTERNAL;
    }
}

MSIX_RT_EXTERN_C __declspec(dllexport) void MSIX_RT_CALL msix_rt_consumer_detach(void* session) MSIX_RT_NOEXCEPT {
    try {
        auto* demo = static_cast<Demo*>(session);
        if (demo) {
            demo->detach();
            delete demo;
        }
    } catch (...) {
    }
}
