// World instances (C009). See instances.hpp.
#include "msix/gameplay/instances.hpp"

#include "internal.hpp"

#include <cmath>
#include <format>

namespace msix::gameplay {

using detail::invalid;

namespace {

bool valid_instance(std::string_view s) { return !s.empty() && detail::valid_text(s, 160); }

bool valid_location(const Location& l) {
    return std::isfinite(l.x) && std::isfinite(l.y) && std::isfinite(l.z) && std::isfinite(l.heading) && std::abs(l.x) < 1e9 &&
           std::abs(l.y) < 1e9 && std::abs(l.z) < 1e9 && std::abs(l.heading) <= 360.0 && detail::valid_text(l.world, 64);
}

Value location_value(const Location& l) { return Value::map({{"x", l.x}, {"y", l.y}, {"z", l.z}, {"heading", l.heading}, {"world", l.world}}); }

} // namespace

Result<std::unique_ptr<InstanceService>> InstanceService::create(InstanceConfig cfg, EventSink events) {
    if (!valid_instance(cfg.default_instance)) return invalid("default_instance must be 1-160 printable characters");
    if (cfg.max_instances < 1 || cfg.max_instances > 1'000'000) return invalid("max_instances must be 1-1000000");
    if (cfg.max_members < 1 || cfg.max_members > 1'000'000) return invalid("max_members must be 1-1000000");
    return std::unique_ptr<InstanceService>(new InstanceService(std::move(cfg), std::move(events)));
}

InstanceService::InstanceService(InstanceConfig config, EventSink events) : cfg_(std::move(config)), events_(std::move(events)) {}
InstanceService::~InstanceService() = default;

void InstanceService::set_event_sink(EventSink sink) { events_ = std::move(sink); }

void InstanceService::emit(std::string_view event, const Value& payload) {
    if (events_) events_(event, payload);
}

Result<Placement> InstanceService::place(std::string_view character_id, std::string_view instance, std::string_view interior_id,
                                         const std::optional<Location>& at, std::string_view property_id) {
    if (character_id.empty() || !detail::valid_text(character_id, 64)) return invalid("character_id must be 1-64 printable characters");
    if (!valid_instance(instance)) return invalid("instance must be 1-160 printable characters");
    if (!detail::valid_text(interior_id, 128)) return invalid("interior_id must be at most 128 printable characters");
    if (!detail::valid_text(property_id, 64)) return invalid("property_id must be at most 64 printable characters");
    if (at && !valid_location(*at)) return invalid("the location must be finite coordinates (|x|, |y|, |z| < 1e9), a heading of at most 360 and a world of up to 64 characters");
    const bool to_default = instance == cfg_.default_instance;
    Placement out, before;
    {
        std::lock_guard lock(mutex_);
        const std::string id(character_id);
        auto it = placed_.find(id);
        before = it != placed_.end() ? it->second : Placement{id, cfg_.default_instance, "", "", 0};
        if (before.instance == instance && before.interior_id == interior_id && before.property_id == property_id) return before;
        if (!to_default) {
            auto occ = occupied_.find(std::string(instance));
            if (occ == occupied_.end()) {
                if (occupied_.size() >= cfg_.max_instances)
                    return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("at most {} instances may be occupied", cfg_.max_instances));
            } else {
                if (occ->second.first != interior_id)
                    return failure(ErrorCode::InvalidState, reason::kUnavailable, "the instance presents another interior");
                if (occ->second.second >= cfg_.max_members && before.instance != instance)
                    return failure(ErrorCode::LimitExceeded, reason::kCapacity, std::format("an instance holds at most {} characters", cfg_.max_members));
            }
        }
        // Leave the old instance.
        if (it != placed_.end()) {
            auto occ = occupied_.find(before.instance);
            if (occ != occupied_.end() && --occ->second.second == 0) occupied_.erase(occ);
            placed_.erase(it);
        }
        out = {id, std::string(instance), std::string(interior_id), std::string(property_id), ++revision_};
        if (!to_default) {
            auto& occ = occupied_[out.instance];
            occ.first = out.interior_id;
            ++occ.second;
            placed_[id] = out;
        }
    }
    if (before.instance != out.instance)
        emit("gameplay.instance.left", Value::map({{"character_id", out.character_id}, {"instance", before.instance}, {"reason", "moved"}}));
    emit("gameplay.instance.entered", Value::map({{"character_id", out.character_id}, {"instance", out.instance}, {"interior_id", out.interior_id},
                                                  {"property_id", out.property_id}, {"location", at ? location_value(*at) : Value()},
                                                  {"previous", before.instance}}));
    return out;
}

Result<Placement> InstanceService::return_to_world(std::string_view character_id, const std::optional<Location>& at) {
    return place(character_id, cfg_.default_instance, {}, at);
}

void InstanceService::forget(std::string_view character_id, std::string_view reason) {
    std::string left;
    {
        std::lock_guard lock(mutex_);
        auto it = placed_.find(std::string(character_id));
        if (it == placed_.end()) return;
        left = it->second.instance;
        auto occ = occupied_.find(left);
        if (occ != occupied_.end() && --occ->second.second == 0) occupied_.erase(occ);
        placed_.erase(it);
        ++revision_;
    }
    emit("gameplay.instance.left", Value::map({{"character_id", std::string(character_id)}, {"instance", left}, {"reason", std::string(reason)}}));
}

Placement InstanceService::of(std::string_view character_id) const {
    std::lock_guard lock(mutex_);
    if (auto it = placed_.find(std::string(character_id)); it != placed_.end()) return it->second;
    return {std::string(character_id), cfg_.default_instance, "", "", 0};
}

std::vector<std::string> InstanceService::members(std::string_view instance) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    for (const auto& [c, p] : placed_)
        if (p.instance == instance) out.push_back(c);
    return out;
}

std::vector<InstanceSummary> InstanceService::instances() const {
    std::lock_guard lock(mutex_);
    std::vector<InstanceSummary> out;
    for (const auto& [id, occ] : occupied_) out.push_back({id, occ.first, occ.second});
    return out;
}

Value to_value(const Placement& p) {
    return Value::map({{"character_id", p.character_id}, {"instance", p.instance}, {"interior_id", p.interior_id}, {"property_id", p.property_id},
                       {"revision", std::to_string(p.revision)}});
}

} // namespace msix::gameplay
