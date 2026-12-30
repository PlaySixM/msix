// SynthApp UI consumer (C003): the application-side UI bridge running inside SynthApp through
// the runtime ABI only (topology T1, msix_rt_bootstrap.h). SynthApp knows nothing about UI: the
// consumer gets the device and overlay pass from msix.render.d3d11 and the input stream from
// msix.input.events, and drives msix::rt::ui::UiBridge from the ABI's thread roles.
//
// The UI host is the SYNTHETIC peer (SIMULATED, not CEF), launched in an AppContainer.
//
// consumer-args (separated by ','):
//   peer=<absolute path>   UI-host executable (required)
//   stage                  development: copy the peer into an AppContainer-readable folder first
//   pace                   sleep 16 ms per frame (headless SynthApp otherwise runs flat out)
//   crash=<frame>          kill the UI host at that frame to demonstrate recovery
#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/sdk/consumer.hpp"
#include "msix/runtime/ui_bridge/bridge.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

using namespace msix::rt;
using Microsoft::WRL::ComPtr;

namespace {

const char* cursor_name(std::uint32_t c) {
    switch (c) {
    case ui::kGameCursor: return "game";
    case MSIX_UI_IPC_CURSOR_POINTER: return "pointer";
    case MSIX_UI_IPC_CURSOR_HAND: return "hand";
    case MSIX_UI_IPC_CURSOR_IBEAM: return "ibeam";
    case MSIX_UI_IPC_CURSOR_NONE: return "none";
    default: return "other";
    }
}

class UiDemo final : public ConsumerCallbacks, public InputHandler, public RenderHandler {
public:
    Status attach(msix_rt_provider_open_fn open, std::string_view args) {
        std::filesystem::path peer;
        for (std::size_t p = 0; p <= args.size();) {
            const std::size_t e = std::min(args.find(',', p), args.size());
            const std::string_view kv = args.substr(p, e - p);
            if (kv.rfind("peer=", 0) == 0)
                peer = std::filesystem::path(std::string(kv.substr(5)));
            else if (kv == "stage")
                stage_ = true;
            else if (kv == "pace")
                pace_ = true;
            else if (kv.rfind("crash=", 0) == 0)
                crash_at_ = std::strtoull(std::string(kv.substr(6)).c_str(), nullptr, 10);
            p = e + 1;
        }
        if (peer.empty() || !peer.is_absolute())
            return Status(Errc::invalid_argument, "ui consumer: peer=<absolute path> is required");
        container_ = L"msix.ui.synthapp." + std::to_wstring(GetCurrentProcessId());
        if (stage_) {
            auto s = ui::stage_for_appcontainer(peer, container_);
            if (!s)
                return s.status();
            peer = staged_ = *s;
        }
        ui::BridgeConfig c;
        c.host_executable = peer;
        c.container_name = container_;
        bridge_ = std::make_unique<ui::UiBridge>(c);

        OpenOptions o;
        o.consumer_name = "msix.ui-demo";
        auto p = Provider::open(open, o);
        if (!p)
            return p.status();
        provider_ = std::move(*p);
        if (auto st = provider_.start(*this); !st)
            return st;
        auto in = provider_.input_events();
        auto rd = provider_.render_d3d11();
        if (!in || !rd)
            return Status(Errc::unsupported, "ui consumer: needs msix.input.events and msix.render.d3d11");
        input_ = std::move(*in);
        render_ = std::move(*rd);
        auto ir = input_.register_handler(*this);
        if (!ir)
            return ir.status();
        input_reg_ = std::move(*ir);
        auto rr = render_.register_handler(*this);
        if (!rr)
            return rr.status();
        render_reg_ = std::move(*rr);
        say("attached; UI host: synthetic peer (SIMULATED, not CEF) in an AppContainer");
        return {};
    }

    void detach() {
        if (bridge_) {
            bridge_->stop();
            drain();
        }
        render_reg_.reset(); // DEVICE_DETACHED releases the bridge's textures on the render thread
        input_reg_.reset();
        if (bridge_) {
            const auto& s = bridge_->stats();
            std::printf("[ui] summary sessions=%llu frames_shown=%llu rings=%llu views_ready=%d clicks=%d keys=%d texts=%d "
                        "echoes=%d focus_changes=%d cursor_changes=%d consumed=%d passed=%d composited=%d "
                        "protocol_errors=%llu\n",
                        static_cast<unsigned long long>(s.sessions.load()),
                        static_cast<unsigned long long>(s.frames_shown.load()),
                        static_cast<unsigned long long>(s.rings_accepted.load()), views_ready_, clicks_, keys_,
                        texts_, echoes_, focus_changes_, cursor_changes_, consumed_, passed_, composited_,
                        static_cast<unsigned long long>(s.protocol_errors.load()));
        }
        bridge_.reset();
        provider_.shutdown();
        input_ = InputEvents{};
        render_ = RenderD3D11{};
        if (!staged_.empty())
            ui::remove_staged(staged_);
        (void)ui::delete_appcontainer(container_);
    }

    // ---- [presentation] ----
    void on_frame(const msix_rt_frame_info& f) override {
        frame_ = f.frame_index;
        if (!started_ && luid_known_ && width_ > 1 && height_ > 1) {
            started_ = true;
            const std::uint64_t bits = luid_bits_;
            const LUID l{static_cast<DWORD>(bits), static_cast<LONG>(bits >> 32)};
            if (auto st = bridge_->start(l, width_, height_, 1.f); !st)
                say("UI host start failed: " + st.message());
        }
        if (surface_changed_) {
            surface_changed_ = false;
            (void)bridge_->set_surface(width_, height_, 1.f);
        }
        drain();
        script();
        const std::uint32_t cap = bridge_->desired_capture();
        if (cap != capture_) {
            capture_ = cap;
            (void)input_.set_capture(cap);
        }
        if (pace_)
            Sleep(16);
    }

    // ---- [render] ----
    void on_device_event(std::uint32_t ev, void* device, std::uint32_t w, std::uint32_t h, std::uint32_t) override {
        if (ev == MSIX_RT_DEVICE_CREATED) {
            auto* d = static_cast<ID3D11Device*>(device);
            bridge_->on_device_created(d);
            const LUID l = ui::adapter_luid(d);
            luid_bits_ = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(l.HighPart)) << 32) | l.LowPart;
            luid_known_ = true;
            if (w > 1 && h > 1) {
                width_ = w;
                height_ = h;
            }
        } else if (ev == MSIX_RT_DEVICE_RESIZED) {
            width_ = w;
            height_ = h;
            surface_changed_ = true;
        } else { // LOST or DETACHED
            bridge_->on_device_lost();
        }
    }
    void on_overlay(const msix_rt_d3d11_frame& f) override {
        auto* ctx = static_cast<ID3D11DeviceContext*>(f.context);
        if (f.width != width_ || f.height != height_) {
            surface_changed_ = started_.load();
            width_ = f.width;
            height_ = f.height;
        }
        bridge_->render(ctx, static_cast<ID3D11RenderTargetView*>(f.render_target), f.width, f.height);
        if (!composited_ && hud_ != 0 && bridge_->views().size() >= 1 && frame_ > 90)
            composited_ = check_hud_pixel(static_cast<ID3D11Device*>(f.device), ctx,
                                          static_cast<ID3D11RenderTargetView*>(f.render_target));
    }

    // ---- [input] ----
    std::uint32_t on_input(const msix_rt_input_event& e) override {
        const bool used = bridge_->route_input(e);
        (used ? consumed_ : passed_) += 1;
        return used ? MSIX_RT_INPUT_CONSUMED : MSIX_RT_INPUT_PASS;
    }

private:
    void say(const std::string& s) { std::printf("[ui] %s\n", s.c_str()); }

    const char* name(ui::ViewId v) const { return v == hud_ ? "hud" : v == chat_ ? "chat" : v == 0 ? "none" : "?"; }

    void drain() {
        events_.clear();
        bridge_->pump(events_);
        for (auto& e : events_) {
            using K = ui::Event::Kind;
            switch (e.kind) {
            case K::host_ready:
                say("host ready: " + e.text);
                if (hud_ == 0) {
                    ui::ViewSpec hud;
                    hud.resource_id = "demo.hud";
                    hud.view_name = "main";
                    hud.layout.bounds = {10, 10, 150, 70};
                    hud.layout.z = 1;
                    hud.layout.flags |= MSIX_UI_IPC_VIEW_TRANSPARENT;
                    ui::ViewSpec chat = hud;
                    chat.resource_id = "demo.chat";
                    chat.layout.bounds = {10, 110, 300, 60};
                    chat.layout.z = 2;
                    hud_ = bridge_->open_view(hud).value();
                    chat_ = bridge_->open_view(chat).value();
                }
                break;
            case K::host_lost: say("host lost: " + e.text); break;
            case K::host_gave_up: say("host gave up"); break;
            case K::view_state:
                if (e.state == ui::ViewState::ready) {
                    ++views_ready_;
                    say(std::string("view ready: ") + name(e.view));
                }
                break;
            case K::bridge_message:
                ++echoes_;
                clicks_ += e.text.find("\"click\"") != std::string::npos;
                keys_ += e.text.find("\"key\"") != std::string::npos;
                texts_ += e.text.find("\"text\"") != std::string::npos;
                say(std::string("bridge ") + name(e.view) + ": " + e.text);
                break;
            case K::focus_request:
                say(std::string("focus requested by ") + name(e.view) + (e.view == chat_ ? ": granted" : ": ignored"));
                if (e.view == chat_)
                    (void)bridge_->set_focus(chat_);
                break;
            case K::focus_changed:
                ++focus_changes_;
                say(std::string("focus -> ") + name(e.view));
                break;
            case K::cursor_changed:
                ++cursor_changes_;
                say(std::string("cursor ") + cursor_name(e.code));
                break;
            case K::error: say("UI host error " + std::to_string(e.code) + ": " + e.text); break;
            }
        }
    }

    void script() {
        if (frame_ == 60 && hud_ != 0)
            (void)bridge_->send_bridge(hud_, R"({"type":"status","health":87})");
        if (frame_ == 110) { // the input script starts at 120: make sure the views are up
            for (int i = 0; i < 300 && !views_up(); ++i) {
                Sleep(10);
                drain();
            }
        }
        if (frame_ == 200 && chat_ != 0) {
            ui::ViewLayout l;
            l.bounds = {10, 100, 300, 70};
            l.z = 2;
            (void)bridge_->set_layout(chat_, l);
            say("chat resized to 300x70");
        }
        if (crash_at_ != 0 && frame_ == crash_at_) {
            if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, bridge_->host_pid())) {
                say("killing the UI host (recovery demonstration)");
                TerminateProcess(h, 7);
                CloseHandle(h);
            }
        }
        if (crash_at_ != 0 && frame_ == crash_at_ + 100) // the restarted host must be up for round two
            for (int i = 0; i < 400 && !views_up(); ++i) {
                Sleep(10);
                drain();
            }
    }

    bool views_up() const {
        int ready = 0;
        for (auto& v : bridge_->views())
            ready += v.state == ui::ViewState::ready;
        return ready >= 2;
    }

    // Reads one pixel of the HUD (premultiplied, alpha 128, over SynthApp's sky): it must differ
    // from the sky, proving the frame crossed the process boundary and was composited.
    int check_hud_pixel(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv) {
        ComPtr<ID3D11Resource> res;
        rtv->GetResource(&res);
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(res.As(&tex)))
            return 0;
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        d.BindFlags = 0;
        d.MiscFlags = 0;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> st;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &st)))
            return 0;
        ctx->CopyResource(st.Get(), tex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return 0;
        const auto px = *reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(m.pData) +
                                                                  30 * m.RowPitch + 80 * 4);
        ctx->Unmap(st.Get(), 0);
        const std::uint32_t sky = (0xFFu << 24) | (89u << 16) | (140u << 8) | 204u; // 0.35, 0.55, 0.8
        const int dr = static_cast<int>((px >> 16) & 0xFF) - static_cast<int>((sky >> 16) & 0xFF);
        if (dr > 20) {
            say("composited HUD pixel differs from the sky: OK");
            return 1;
        }
        return 0;
    }

    Provider provider_;
    InputEvents input_;
    RenderD3D11 render_;
    SinkRegistration input_reg_, render_reg_;
    std::unique_ptr<ui::UiBridge> bridge_;
    std::vector<ui::Event> events_;
    std::filesystem::path staged_;
    std::wstring container_;
    bool stage_ = false, pace_ = false;
    // Written on the render thread (device events, overlay), read on the presentation thread.
    std::atomic<bool> started_{false}, luid_known_{false}, surface_changed_{false};
    std::atomic<std::uint64_t> luid_bits_{0};
    std::atomic<std::uint32_t> width_{1}, height_{1};
    std::uint32_t capture_ = 0;
    std::uint64_t frame_ = 0, crash_at_ = 0;
    ui::ViewId hud_ = 0, chat_ = 0;
    int views_ready_ = 0, clicks_ = 0, keys_ = 0, texts_ = 0, echoes_ = 0, focus_changes_ = 0, cursor_changes_ = 0,
        consumed_ = 0, passed_ = 0, composited_ = 0;
};

} // namespace

MSIX_RT_EXTERN_C __declspec(dllexport) msix_rt_result MSIX_RT_CALL
msix_rt_consumer_attach(const msix_rt_attach_info* info, void** out_session) MSIX_RT_NOEXCEPT {
    try {
        if (!info || !out_session || info->struct_size < sizeof(msix_rt_attach_info) || !info->open)
            return MSIX_RT_E_INVALID_ARGUMENT;
        auto demo = std::make_unique<UiDemo>();
        const Status st = demo->attach(info->open, to_view(info->args));
        if (!st) {
            std::printf("[ui] attach failed: %s\n", st.message().c_str());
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
        auto* demo = static_cast<UiDemo*>(session);
        if (demo) {
            demo->detach();
            delete demo;
        }
    } catch (...) {
    }
}
