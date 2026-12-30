// MSix runtime provider TEMPLATE (C++20, provider kit). Copy this file into your integration
// and replace every "TODO(integrate)" with calls into your application's SUPPORTED, documented
// extension interface. Do not use injection, hooking, memory patching or protection bypasses.
//
// As shipped, the TODOs are backed by a small in-memory stand-in (class AppApi below), so the
// template builds and passes the conformance suite. Keep it passing while you replace it:
//   msix_rt_conformance <absolute path to your provider.dll> --require-full
//
// Steps (docs/runtime/PROVIDER_SDK_GUIDE.md walks through each):
//   1. Identity: ProviderConfig (name, version, application, build evidence, limits).
//   2. Threads: open is called on your simulation/presentation thread; declare render and input
//      threads if they differ (enable_render / enable_input).
//   3. World lifecycle: host_world_ready() / host_world_lost() from your load/unload notifications;
//      host_frame() once per frame at a stable sync point.
//   4. Entities: spawn/move/despawn kinematic, non-simulated objects; report objects your
//      application destroys itself with host_entity_destroyed().
//   5. Conversion: your units/axes <-> canonical (metres, right-handed, +Z up, +Y forward).
//   6. Optional: observation, intent, render overlay, input forwarding, extension capabilities.
//   7. Test control: only in test builds (ProviderConfig::enable_test_control).
#include "msix/runtime/sdk/provider_kit.hpp"

#include <cmath>
#include <unordered_map>

namespace pk = msix::rt::pk;
using msix::rt::Errc;
using msix::rt::Result;
using msix::rt::Status;

namespace {

// ---- Stand-in for your application's API. Delete it and call the real interface. -----------
class AppApi {
public:
    struct Transform {
        double x, y, z;   // TODO(integrate): your units and axes
        double yaw_deg;
    };
    std::uint64_t spawn(const std::string&, const Transform& t) {
        objects_[++next_] = t;
        return next_;
    }
    void set_transform(std::uint64_t id, const Transform& t) { objects_[id] = t; }
    void destroy(std::uint64_t id) { objects_.erase(id); }
    bool player(Transform& out) const {
        out = {0, 0, 0, 0};
        return true;
    }

private:
    std::unordered_map<std::uint64_t, Transform> objects_;
    std::uint64_t next_ = 0;
};

// ---- Conversion: your frame <-> canonical (ABI spec §8). ----------------------------------------
// TODO(integrate): replace with your conventions. This stand-in already uses canonical values.
msix_rt_pose to_canonical(const AppApi::Transform& t) {
    msix_rt_pose p{};
    p.position = {t.x, t.y, t.z};
    const double half = -t.yaw_deg * 3.14159265358979323846 / 360.0; // heading clockwise from +Y
    p.orientation = {0.f, 0.f, float(std::sin(half)), float(std::cos(half))};
    return p;
}
AppApi::Transform from_canonical(const msix_rt_pose& p) {
    const auto& q = p.orientation;
    const double theta = std::atan2(2.0 * (double(q.w) * q.z + double(q.x) * q.y), 1.0 - 2.0 * (double(q.y) * q.y + double(q.z) * q.z));
    return {p.position.x, p.position.y, p.position.z, -theta * 180.0 / 3.14159265358979323846};
}

class TemplateProvider final : public pk::Provider, private pk::EntityBackend, private pk::ObservationBackend {
public:
    TemplateProvider() : pk::Provider(config()) {
        set_entity_backend(this);
        set_observation_backend(this);
        // TODO(integrate): set_intent_backend, enable_input(thread), enable_render(thread), and
        // add_capability(...) for extension capabilities your application supports.
    }

    // TODO(integrate): call these from your application's notifications (presentation thread):
    //   world loaded            -> host_world_ready()
    //   world about to unload   -> host_world_lost()   (objects must still exist)
    //   once per frame          -> host_frame(delta_us)
    //   object destroyed by you -> host_entity_destroyed(app_ref, reason)

private:
    static pk::ProviderConfig config() {
        pk::ProviderConfig c;
        c.name = "vendor.example.template"; // TODO(integrate): reverse-domain provider id
        c.version = "0.1.0";
        c.application = "Template application"; // TODO(integrate): application and build
        c.build_evidence = "template";
        c.max_entities = 128;
#ifdef MSIX_RT_ENABLE_TEST_CONTROL
        c.enable_test_control = true; // test builds only: never in a release build of a real host
#endif
        return c;
    }

    void on_opened() override {
        host_world_ready(); // TODO(integrate): only if your world is already loaded at open
    }

    // ---- EntityBackend: kinematic, non-simulated objects (ABI spec §7.3) ----
    std::vector<std::string> archetypes() const override {
        return {"sixm.marker"}; // TODO(integrate): the archetypes your application can present
    }
    Result<std::uint64_t> spawn(std::string_view archetype, const msix_rt_pose& pose, std::uint64_t) override {
        // TODO(integrate): spawn with AI, physics authority and persistence disabled.
        return app_.spawn(std::string(archetype), from_canonical(pose));
    }
    void move(std::uint64_t ref, const msix_rt_entity_state& s) override { app_.set_transform(ref, from_canonical(s.pose)); }
    void despawn(std::uint64_t ref) noexcept override { app_.destroy(ref); }

    // ---- ObservationBackend (ABI spec §7.1) ----
    Result<pk::ObservationSample> observe() override {
        AppApi::Transform t{};
        if (!app_.player(t))
            return Status(Errc::not_found, "no local participant");
        pk::ObservationSample s;
        s.capture_time_us = pk::qpc_now_us(); // TODO(integrate): the actual capture time, same clock
        s.pose = to_canonical(t);
        return s;
    }

    AppApi app_;
};

} // namespace

MSIX_RT_PK_EXPORT_ENTRY_WITH([] { return std::make_unique<TemplateProvider>(); })
