// Example provider in C++ built on the MSix provider kit (msix/runtime/sdk/provider_kit.hpp).
//
// It stands in for an application's supported extension interface: a tiny synthetic world
// (no game, no proprietary binary) with
//   - remote entities: kinematic objects the consumer creates, moves and retires,
//   - a local participant walking a circle (msix.local.observe),
//   - movement intent with a focus flag (msix.input.intent),
//   - a real D3D11 device on WARP rendering to an off-screen target (msix.render.d3d11),
//   - forwarded input (msix.input.events),
//   - msix.test.control when built with MSIX_RT_EXAMPLE_TEST_CONTROL=1 (test builds only).
//
// An integration engineer replaces SyntheticWorld with calls into the real application's
// documented API and keeps the rest. See docs/runtime/PROVIDER_SDK_GUIDE.md.
#include "msix/runtime/sdk/provider_kit.hpp"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cmath>
#include <unordered_map>

#pragma comment(lib, "d3d11.lib")

#ifndef MSIX_RT_EXAMPLE_TEST_CONTROL
#define MSIX_RT_EXAMPLE_TEST_CONTROL 0
#endif

using Microsoft::WRL::ComPtr;
namespace pk = msix::rt::pk;
using msix::rt::Errc;
using msix::rt::Result;
using msix::rt::Status;

namespace {

/// The "application": objects with poses in the application's own units. This example uses
/// the canonical frame directly; a real adapter converts units, axes and origin here.
struct SyntheticWorld {
    std::unordered_map<std::uint64_t, msix_rt_pose> objects;
    std::uint64_t next_ref = 100;
    double clock_s = 0;
    bool focused = true;
};

class ExampleProvider final : public pk::Provider,
                              private pk::EntityBackend,
                              private pk::ObservationBackend,
                              private pk::IntentBackend,
                              private pk::RenderTestBackend {
public:
    ExampleProvider() : pk::Provider(make_config()) {
        set_entity_backend(this);
        set_observation_backend(this);
        set_intent_backend(this);
        set_render_test_backend(this);
        enable_input();  // input thread = presentation thread in this example
        enable_render(); // render thread = presentation thread in this example
    }

private:
    static pk::ProviderConfig make_config() {
        pk::ProviderConfig c;
        c.name = "msix.example.cpp-provider";
        c.version = "0.1.0";
        c.application = "synthetic example world";
        c.build_evidence = "examples/runtime/cpp_provider";
        c.max_entities = 64;
        c.flags = MSIX_RT_PROVIDER_FRAMES_WHILE_PAUSED;
        c.input_queue_capacity = 32;
        c.enable_test_control = MSIX_RT_EXAMPLE_TEST_CONTROL != 0;
        return c;
    }

    // ---- kit hooks ----
    void on_opened() override {
        create_device();
        host_world_ready(); // the example's world is loaded before any consumer starts
    }
    void on_closing() override { release_device(); }

    Status test_pump_frames(std::uint32_t n) override {
        for (std::uint32_t i = 0; i < n; ++i) {
            world_.clock_s += 1.0 / 60.0;
            host_frame(16667);
        }
        return {};
    }
    Status test_unload_world() override {
        host_world_lost();        // releases consumer objects through despawn, then LOST
        world_.objects.clear();   // the application's own unload
        return {};
    }

    // ---- EntityBackend ----
    std::vector<std::string> archetypes() const override { return {"sixm.marker", "msix.example.box"}; }
    Result<std::uint64_t> spawn(std::string_view, const msix_rt_pose& pose, std::uint64_t) override {
        const auto ref = world_.next_ref++;
        world_.objects[ref] = pose;
        return ref;
    }
    void move(std::uint64_t ref, const msix_rt_entity_state& s) override { world_.objects[ref] = s.pose; }
    void despawn(std::uint64_t ref) noexcept override { world_.objects.erase(ref); }

    // ---- ObservationBackend ----
    Result<pk::ObservationSample> observe() override {
        pk::ObservationSample s;
        s.capture_time_us = pk::qpc_now_us();
        const double a = world_.clock_s * 0.5;
        s.pose.position = {10.0 * std::cos(a), 10.0 * std::sin(a), 0.0};
        // Facing along the circle's tangent: heading from the quaternion helper's convention.
        const double theta = a + 3.14159265358979323846 / 2; // tangent direction, CCW from +X
        const double yaw = theta - 3.14159265358979323846 / 2; // rotation about +Z from +Y
        s.pose.orientation = {0.f, 0.f, float(std::sin(yaw / 2)), float(std::cos(yaw / 2))};
        s.velocity = msix_rt_vec3f{float(-5.0 * std::sin(a)), float(5.0 * std::cos(a)), 0.f};
        return s;
    }

    // ---- IntentBackend ----
    pk::IntentSample sample() override {
        pk::IntentSample s;
        s.focused = world_.focused;
        s.move = {0.f, 1.f, 0.f};
        s.heading_deg = 0.f;
        return s;
    }

    // ---- RenderTestBackend: renders to an off-screen target on WARP ----
    Status render_frames(std::uint32_t n) override {
        if (!device_)
            return Status(Errc::device_lost, "render_frames");
        for (std::uint32_t i = 0; i < n; ++i) {
            const float clear[4] = {0.1f, 0.1f, 0.2f, 1.f};
            context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
            context_->ClearRenderTargetView(rtv_.Get(), clear); // the "scene"
            msix_rt_d3d11_frame f{};
            f.struct_size = sizeof f;
            f.device = device_.Get();
            f.context = context_.Get();
            f.render_target = rtv_.Get();
            f.width = k_width;
            f.height = k_height;
            f.dxgi_format = DXGI_FORMAT_B8G8R8A8_UNORM;
            f.frame_index = ++render_index_;
            render_overlay(f);
            context_->Flush();
        }
        return {};
    }
    Status simulate_device_loss() override {
        release_device();
        render_device_event(MSIX_RT_DEVICE_LOST, nullptr, k_width, k_height, DXGI_FORMAT_B8G8R8A8_UNORM);
        create_device();
        return device_ ? Status{} : Status(Errc::device_lost, "recreate");
    }

    void create_device() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                     1, D3D11_SDK_VERSION, &device_, nullptr, &context_)))
            return;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = k_width;
        td.Height = k_height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &target_)) ||
            FAILED(device_->CreateRenderTargetView(target_.Get(), nullptr, &rtv_))) {
            release_device();
            return;
        }
        render_device_event(MSIX_RT_DEVICE_CREATED, device_.Get(), k_width, k_height, DXGI_FORMAT_B8G8R8A8_UNORM);
    }
    void release_device() {
        if (context_)
            context_->ClearState();
        rtv_.Reset();
        target_.Reset();
        context_.Reset();
        device_.Reset();
    }

    static constexpr std::uint32_t k_width = 256, k_height = 144;
    SyntheticWorld world_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> target_;
    ComPtr<ID3D11RenderTargetView> rtv_;
    std::uint64_t render_index_ = 0;
};

} // namespace

MSIX_RT_PK_EXPORT_ENTRY_WITH([] { return std::make_unique<ExampleProvider>(); })
