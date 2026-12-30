// SynthApp gameplay-mapping consumer (C003 phase 4, topology T1).
//
// Shows how a SixM adapter turns the server's persistent data (A006 appearance.v1 documents,
// property definitions and instance ids) into msix.character and msix.world.places calls, using
// sdk/gameplay_mapping.hpp with an explicit binding for SynthApp. Reads the synthetic documents in
// examples/runtime/synthapp/data (consumer-args: data=<absolute folder>).
//
// The binding deliberately names one parameter SynthApp does not have (eye colour -> colour.eyes)
// to show that an unusable binding is reported and the role becomes unsupported.
#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/sdk/consumer.hpp"
#include "msix/runtime/sdk/gameplay_mapping.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace msix::rt;
namespace gm = msix::rt::gameplay;

namespace {

gm::AppearanceBinding synthapp_binding() {
    gm::AppearanceBinding b;
    b.archetypes = {{"human", "synth.human"}, {"robot", "synth.robot"}};
    gm::ArchetypeBinding h;
    h.skin_tone = "colour.skin";
    h.palettes["colour.skin"] = {{0.96, 0.80, 0.69}, {0.89, 0.67, 0.53}, {0.76, 0.53, 0.38},
                                 {0.58, 0.39, 0.25}, {0.42, 0.27, 0.16}, {0.27, 0.17, 0.10}};
    h.hair_style = "hair.style";
    h.hair_color = "colour.hair";
    h.palettes["colour.hair"] = {{0.05, 0.04, 0.03}, {0.30, 0.18, 0.08}, {0.70, 0.52, 0.30}, {0.55, 0.12, 0.05},
                                 {0.80, 0.80, 0.78}};
    h.eye_color = "colour.eyes"; // not offered by SynthApp: reported by check_binding
    h.face_morphs = {{"jaw", "face.jaw"}, {"nose", "face.nose"}, {"eyes", "face.eyes"}};
    h.body = {{"height", "body.height"}, {"build", "body.build"}};
    h.clothing = {{"torso", {"outfit.top", ""}}, {"legs", {"outfit.legs", ""}}, {"feet", {"outfit.feet", ""}}};
    h.accessories = {{"hat", {"acc.hat", ""}}, {"glasses", {"acc.glasses", ""}}};
    b.by_runtime_archetype["synth.human"] = h;
    gm::ArchetypeBinding r;
    r.skin_tone = "colour.paint";
    r.palettes["colour.paint"] = {{0.8, 0.8, 0.8}, {0.9, 0.2, 0.1}, {0.1, 0.3, 0.9}, {0.95, 0.75, 0.1}};
    r.accessories = {{"antenna", {"acc.antenna", ""}}};
    b.by_runtime_archetype["synth.robot"] = r;
    return b;
}

gm::InteriorBinding synthapp_interiors() {
    gm::InteriorBinding b;
    b.interiors = {{"interior.apartment.small", "interior.apartment_03"},
                   {"interior.garage.small", "interior.garage_01"},
                   {"interior.office.medium", "property.office_07"},
                   {"interior.house.family", "property.house_12"}};
    return b;
}

std::string read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

class MappingDemo final : public ConsumerCallbacks {
public:
    Status attach(msix_rt_provider_open_fn open, std::string_view args) {
        if (args.rfind("data=", 0) == 0)
            data_ = std::filesystem::path(std::string(args.substr(5)));
        if (data_.empty() || !data_.is_absolute())
            return Status(Errc::invalid_argument, "mapping consumer: data=<absolute folder> is required");
        OpenOptions o;
        o.consumer_name = "msix.mapping-demo";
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
        if (auto pl = provider_.query(MSIX_RT_CAP_PLACES, 1, sizeof(msix_rt_places_api)))
            places_ = static_cast<const msix_rt_places_api*>(*pl);
        if (!chr_ || !places_)
            return Status(Errc::unsupported, "mapping consumer: needs msix.character and msix.world.places");
        if (auto st = provider_.start(*this); !st)
            return st;
        sink_.struct_size = sizeof sink_;
        sink_.self = this;
        sink_.on_place_event = [](void* self, const msix_rt_place_event* e) noexcept {
            try {
                static_cast<MappingDemo*>(self)->on_place(*e);
            } catch (...) {
            }
        };
        places_->set_sink(places_->self, &sink_);
        return {};
    }

    void detach() {
        if (places_)
            places_->set_sink(places_->self, nullptr);
        for (auto& h : created_)
            if (remote_.holds(h))
                (void)remote_.retire(h);
        std::printf("[map] summary documents=%d accepted=%d rejected=%d rejections=%d applied=%d provider_issues=%d "
                    "properties=%d entered=%d\n",
                    documents_, accepted_, rejected_docs_, rejections_, applied_, provider_issues_, properties_, entered_);
        provider_.shutdown();
        remote_ = RemoteEntities{};
    }

    void on_frame(const msix_rt_frame_info& f) override {
        if (f.world == 0)
            return;
        frame_hint_ = f.frame_index;
        if (!done_appearance_) {
            done_appearance_ = true;
            appearance();
        }
        if (pending_change_.world != 0 && f.frame_index > change_frame_) {
            apply(pending_change_, change_doc_, "appearance_human_change.json (after creation)");
            pending_change_ = {};
            properties_at_ = f.frame_index + 5; // the garage changes the world: characters are lost
        }
        if (properties_at_ != 0 && f.frame_index >= properties_at_) {
            properties_at_ = 0;
            properties();
        }
        if (enter_) {
            enter_ = false;
            std::uint64_t req = 0;
            const msix_rt_result r =
                places_->transition(places_->self, to_abi(target_.place), target_.instance, &target_.arrival, &req);
            say("transition " + target_.place + ": " + std::string(result_name(r)));
        }
        if (exit_frame_ != 0 && f.frame_index >= exit_frame_) {
            exit_frame_ = 0;
            std::uint64_t req = 0;
            msix_rt_pose origin{};
            origin.orientation = quat_from_heading(0);
            places_->transition(places_->self, to_abi(""), 0, &origin, &req);
        }
    }

private:
    void say(const std::string& s) { std::printf("[map] %s\n", s.c_str()); }

    void appearance() {
        auto cat = gm::read_catalogue(chr_, places_);
        if (!cat) {
            say("catalogue: " + cat.status().message());
            return;
        }
        catalogue_ = std::move(*cat);
        binding_ = synthapp_binding();
        for (auto& p : gm::check_binding(binding_, catalogue_))
            say("binding problem: " + p.archetype + " " + p.role + ": " + p.problem);
        say("capabilities human: " + gm::capabilities_json(gm::derive_capabilities(binding_, catalogue_, "human")));
        say("capabilities robot: " + gm::capabilities_json(gm::derive_capabilities(binding_, catalogue_, "robot")));
        say("capabilities (flat, every archetype): " + gm::capabilities_json(gm::derive_capabilities(binding_, catalogue_)));

        for (const char* name : {"appearance_human_ok.json", "appearance_human_unsupported.json",
                                 "appearance_human_range.json", "appearance_robot_ok.json"}) {
            const std::string doc = read_file(data_ / name);
            auto t = gm::translate_appearance(doc, binding_, catalogue_);
            ++documents_;
            if (!t.ok()) {
                ++rejected_docs_;
                rejections_ += static_cast<int>(t.rejected.size());
                for (auto& r : t.rejected)
                    say(std::string(name) + ": rejected " + r.path + " (" + r.reason + ")");
                continue;
            }
            ++accepted_;
            say(std::string(name) + ": accepted, " + std::to_string(t.items.size()) + " values for " + t.runtime_archetype);
            msix_rt_pose pose{};
            pose.position = {3.0 + 2.0 * documents_, 0, 4};
            pose.orientation = quat_from_heading(0);
            auto h = remote_.create(t.runtime_archetype, pose);
            if (!h) {
                say("create failed: " + h.status().message());
                continue;
            }
            created_.push_back(*h);
            apply(*h, doc, name);
            if (t.runtime_archetype == "synth.human" && pending_change_.world == 0) {
                pending_change_ = *h; // change it a few frames later: body.height is spawn-only
                change_doc_ = read_file(data_ / "appearance_human_change.json");
                change_frame_ = frame_hint_ + 3;
            }
        }
    }

    void apply(msix_rt_entity_handle h, const std::string& doc, const std::string& name) {
        auto t = gm::translate_appearance(doc, binding_, catalogue_);
        if (!t.ok())
            return;
        const auto v = t.abi();
        msix_rt_appearance_issue issues[32]{};
        std::uint32_t n = 0;
        const msix_rt_result r = chr_->apply_appearance(chr_->self, h, MSIX_RT_APPLY_ATOMIC, v.data(),
                                                        static_cast<std::uint32_t>(v.size()), issues, 32,
                                                        sizeof(msix_rt_appearance_issue), &n);
        for (std::uint32_t i = 0; i < n && i < 32; ++i) {
            ++provider_issues_;
            say(name + ": provider issue " + std::to_string(issues[i].code) + " at " + t.path_of(issues[i].index));
        }
        if (succeeded(r)) {
            ++applied_;
            say(name + ": applied");
        } else {
            say(name + ": apply " + std::string(result_name(r)));
        }
    }

    void properties() {
        const auto interiors = synthapp_interiors();
        std::ifstream cases(data_ / "property_cases.txt");
        std::string line;
        while (std::getline(cases, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const auto bar = line.find('|');
            if (bar == std::string::npos)
                continue;
            const std::string file = line.substr(0, bar), instance = line.substr(bar + 1);
            auto e = gm::translate_property(read_file(data_ / file), instance, interiors, catalogue_);
            ++properties_;
            if (!e.ok()) {
                for (auto& r : e.rejected)
                    say(file + " [" + instance + "]: rejected " + r.path + " (" + r.reason + ")");
                continue;
            }
            char key[32];
            std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(e.instance));
            say(file + " [" + instance + "]: place " + e.place + " instance " + key + (e.isolated ? " isolated" : " shared") +
                (e.changes_world ? " changes-world" : ""));
            if (e.place == "interior.garage_01" && target_.place.empty())
                target_ = e; // enter the first owner's garage
        }
        if (!target_.place.empty()) {
            std::uint64_t req = 0;
            const msix_rt_result r = places_->request_load(places_->self, to_abi(target_.place), &req);
            say("load " + target_.place + ": " + std::string(result_name(r)));
        }
    }

    // Place events arrive in callbacks; calls back into the provider wait for the next frame.
    void on_place(const msix_rt_place_event& e) {
        const std::string place(e.place.data ? e.place.data : "", e.place.data ? e.place.size : 0);
        if (e.type == MSIX_RT_PLACE_EVENT_LOADED && place == target_.place) {
            enter_ = true;
        } else if (e.type == MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED && !place.empty()) {
            ++entered_;
            char key[32];
            std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(e.instance));
            say("entered " + place + " instance " + key);
            exit_frame_ = 1; // leave on the next frame
        } else if (e.type == MSIX_RT_PLACE_EVENT_TRANSITION_FAILED || e.type == MSIX_RT_PLACE_EVENT_LOAD_FAILED) {
            say("place " + place + " failed: " + std::string(result_name(e.reason)));
        }
    }

    Provider provider_;
    RemoteEntities remote_;
    const msix_rt_character_api* chr_ = nullptr;
    const msix_rt_places_api* places_ = nullptr;
    msix_rt_places_sink sink_{};
    std::filesystem::path data_;
    gm::RuntimeCatalogue catalogue_;
    gm::AppearanceBinding binding_;
    gm::PropertyEntry target_;
    std::vector<msix_rt_entity_handle> created_;
    msix_rt_entity_handle pending_change_{};
    std::string change_doc_;
    std::uint64_t change_frame_ = 0, frame_hint_ = 0, exit_frame_ = 0, properties_at_ = 0;
    bool done_appearance_ = false, enter_ = false;
    int documents_ = 0, accepted_ = 0, rejected_docs_ = 0, rejections_ = 0, applied_ = 0, provider_issues_ = 0,
        properties_ = 0, entered_ = 0;
};

} // namespace

MSIX_RT_EXTERN_C __declspec(dllexport) msix_rt_result MSIX_RT_CALL
msix_rt_consumer_attach(const msix_rt_attach_info* info, void** out_session) MSIX_RT_NOEXCEPT {
    try {
        if (!info || !out_session || info->struct_size < sizeof(msix_rt_attach_info) || !info->open)
            return MSIX_RT_E_INVALID_ARGUMENT;
        auto demo = std::make_unique<MappingDemo>();
        const Status st = demo->attach(info->open, to_view(info->args));
        if (!st) {
            std::printf("[map] attach failed: %s\n", st.message().c_str());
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
        auto* demo = static_cast<MappingDemo*>(session);
        if (demo) {
            demo->detach();
            delete demo;
        }
    } catch (...) {
    }
}
