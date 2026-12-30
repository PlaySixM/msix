// World state (C009). See world_state.hpp.
#include "msix/gameplay/world_state.hpp"

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace msix::gameplay {

using detail::invalid;

namespace {

constexpr double kDay = 86'400.0;

Status unsupported(std::string_view message) { return failure(ErrorCode::InvalidArgument, reason::kUnsupported, message); }

/// A stage without a transition gets 30 s, or the configured maximum if that is lower.
void default_transitions(std::vector<WeatherStage>& stages, std::int64_t max) {
    for (auto& s : stages)
        if (s.transition_s == -1) s.transition_s = std::min<std::int64_t>(30, max);
}

Result<std::set<std::string>> names_of(const Value& v, std::string_view key, std::size_t max_count) {
    std::set<std::string> out;
    const Value* list = v.find(key);
    if (list == nullptr || list->is_nil()) return out;
    if (!list->is_array()) return invalid(std::string(key) + " must be a list of names");
    if (list->as_array().size() > max_count) return invalid(std::format("{} has more than {} names", key, max_count));
    for (const auto& n : list->as_array()) {
        if (!n.is_string() || !detail::valid_id(n.as_string(), 32)) return invalid(std::string(key) + " names must be 1-32 of a-z, 0-9, '.', '_', '-'");
        out.insert(n.as_string());
    }
    return out;
}

Value names_value(const std::set<std::string>& s) {
    Value::Array a;
    for (const auto& x : s) a.emplace_back(x);
    return Value(std::move(a));
}

} // namespace

Result<WorldCapabilities> WorldCapabilities::from_value(const Value& v) {
    WorldCapabilities c;
    if (v.is_nil()) return c;
    if (!v.is_map()) return invalid("world capabilities must be a table");
    for (const auto& e : v.as_map())
        if (e.key != "weathers" && e.key != "density_channels" && e.key != "clock") return invalid("unknown world capability '" + e.key.substr(0, 32) + "'");
    auto w = names_of(v, "weathers", 128);
    if (!w) return w.error();
    auto d = names_of(v, "density_channels", 32);
    if (!d) return d.error();
    c.weathers = std::move(w).value();
    c.density_channels = std::move(d).value();
    if (const Value* clock = v.find("clock"); clock != nullptr && !clock->is_nil()) {
        if (!clock->is_bool()) return invalid("clock must be true or false");
        c.clock = clock->as_bool();
    }
    return c;
}

Value WorldCapabilities::to_value() const {
    return Value::map({{"weathers", names_value(weathers)}, {"density_channels", names_value(density_channels)}, {"clock", clock}});
}

Result<std::unique_ptr<WorldStateService>> WorldStateService::create(WorldCapabilities caps, WorldConfig cfg, Clock clock, EventSink events) {
    if (cfg.start_hour < 0 || cfg.start_hour > 23 || cfg.start_minute < 0 || cfg.start_minute > 59) return invalid("start time must be 00:00-23:59");
    if (!std::isfinite(cfg.time_scale) || cfg.time_scale < 0.001 || cfg.time_scale > 3600) return invalid("time_scale must be 0.001-3600");
    if (cfg.max_transition_s < 0 || cfg.max_transition_s > 3600) return invalid("max_transition_s must be 0-3600");
    std::unique_ptr<WorldStateService> s(new WorldStateService(std::move(caps), std::move(cfg), std::move(clock), std::move(events)));
    const WorldConfig& c = s->cfg_;
    if (!c.weather.empty() && !s->caps_.weathers.contains(c.weather)) return unsupported("weather '" + c.weather.substr(0, 32) + "' is not supported");
    default_transitions(s->cfg_.weather_cycle, c.max_transition_s);
    if (c.weather_cycle.size() > 64) return invalid("a weather cycle has at most 64 stages");
    for (const auto& st : c.weather_cycle)
        if (Status e = s->check_stage(st); !e) return e;
    for (const auto& [channel, value] : c.density) {
        if (!s->caps_.density_channels.contains(channel)) return unsupported("density channel '" + channel.substr(0, 32) + "' is not supported");
        if (!std::isfinite(value) || value < 0 || value > 1) return invalid("density values must be 0-1");
    }
    const std::int64_t now = s->clock_();
    s->base_ms_ = now;
    s->base_game_s_ = static_cast<double>(c.start_hour * 3600 + c.start_minute * 60);
    s->scale_ = c.time_scale;
    s->frozen_ = c.time_frozen;
    for (const auto& ch : s->caps_.density_channels) s->density_[ch] = 1.0;
    for (const auto& [channel, value] : c.density) s->density_[channel] = value;
    s->weather_ = c.weather;
    s->weather_at_ = now;
    if (!c.weather_cycle.empty()) {
        s->cycle_ = c.weather_cycle;
        s->stage_ = 0;
        s->stage_started_ = now;
        s->weather_ = s->cycle_[0].weather;
    }
    return s;
}

WorldStateService::WorldStateService(WorldCapabilities caps, WorldConfig cfg, Clock clock, EventSink events)
    : caps_(std::move(caps)), cfg_(std::move(cfg)), clock_(clock ? std::move(clock) : Clock(detail::unix_ms_now)), events_(std::move(events)) {}

WorldStateService::~WorldStateService() = default;

void WorldStateService::set_event_sink(EventSink sink) { events_ = std::move(sink); }

Status WorldStateService::check_stage(const WeatherStage& s) const {
    if (!caps_.weathers.contains(s.weather)) return unsupported("weather '" + s.weather.substr(0, 32) + "' is not supported");
    if (s.duration_s < 10 || s.duration_s > 7 * 86'400) return invalid("a weather stage lasts 10 s to 7 days");
    if (s.transition_s < 0 || s.transition_s > cfg_.max_transition_s) return invalid(std::format("transition_s must be 0-{}", cfg_.max_transition_s));
    return {};
}

double WorldStateService::game_seconds(std::int64_t now) const {
    if (frozen_ || now <= base_ms_) return base_game_s_;
    return base_game_s_ + static_cast<double>(now - base_ms_) / 1000.0 * scale_;
}

void WorldStateService::rebase(std::int64_t now) {
    base_game_s_ = game_seconds(now);
    base_ms_ = now;
}

WorldSnapshot WorldStateService::snapshot() const {
    WorldSnapshot s;
    const std::int64_t now = clock_();
    s.revision = revision_;
    s.at = now;
    const double total = game_seconds(now);
    const double day = std::floor(total / kDay);
    const auto of_day = static_cast<std::int64_t>(total - day * kDay);
    s.clock.day = static_cast<std::int64_t>(day);
    s.clock.hour = of_day / 3600;
    s.clock.minute = (of_day / 60) % 60;
    s.clock.second = of_day % 60;
    s.clock.time_scale = scale_;
    s.clock.frozen = frozen_;
    s.weather = weather_;
    s.previous_weather = previous_;
    s.weather_changed_at = weather_at_;
    s.transition_s = transition_s_;
    s.weather_cycle = !cycle_.empty();
    s.density = density_;
    return s;
}

void WorldStateService::changed(std::string_view event, const Value& payload) {
    ++revision_;
    if (!events_) return;
    events_(event, payload);
    events_("gameplay.world.changed", to_value(snapshot()));
}

Status WorldStateService::set_time(std::int64_t hour, std::int64_t minute, std::int64_t second) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return invalid("time must be 00:00:00-23:59:59");
    const std::int64_t now = clock_();
    rebase(now);
    const double day = std::floor(base_game_s_ / kDay);
    base_game_s_ = day * kDay + static_cast<double>(hour * 3600 + minute * 60 + second);
    const auto s = snapshot();
    changed("gameplay.world.time_changed", Value::map({{"day", s.clock.day}, {"hour", s.clock.hour}, {"minute", s.clock.minute},
                                                       {"second", s.clock.second}, {"time_scale", scale_}, {"frozen", frozen_}}));
    return {};
}

Status WorldStateService::set_time_scale(double scale) {
    if (!std::isfinite(scale) || scale < 0.001 || scale > 3600) return invalid("time_scale must be 0.001-3600");
    const std::int64_t now = clock_();
    rebase(now);
    if (scale == scale_) return {};
    scale_ = scale;
    const auto s = snapshot();
    changed("gameplay.world.time_changed", Value::map({{"day", s.clock.day}, {"hour", s.clock.hour}, {"minute", s.clock.minute},
                                                       {"second", s.clock.second}, {"time_scale", scale_}, {"frozen", frozen_}}));
    return {};
}

Status WorldStateService::freeze_time(bool frozen) {
    const std::int64_t now = clock_();
    rebase(now);
    if (frozen == frozen_) return {};
    frozen_ = frozen;
    const auto s = snapshot();
    changed("gameplay.world.time_changed", Value::map({{"day", s.clock.day}, {"hour", s.clock.hour}, {"minute", s.clock.minute},
                                                       {"second", s.clock.second}, {"time_scale", scale_}, {"frozen", frozen_}}));
    return {};
}

void WorldStateService::apply_weather(std::string weather, std::int64_t transition_s, std::int64_t now) {
    previous_ = weather_;
    weather_ = std::move(weather);
    weather_at_ = now;
    transition_s_ = transition_s;
    changed("gameplay.world.weather_changed", Value::map({{"weather", weather_}, {"previous_weather", previous_}, {"transition_s", transition_s_},
                                                          {"cycle", !cycle_.empty()}}));
}

Status WorldStateService::set_weather(std::string_view weather, std::int64_t transition_s) {
    if (caps_.weathers.empty()) return unsupported("the runtime publishes no weather");
    if (!caps_.weathers.contains(std::string(weather))) return unsupported("weather '" + std::string(weather.substr(0, 32)) + "' is not supported");
    if (transition_s < 0 || transition_s > cfg_.max_transition_s) return invalid(std::format("transition_s must be 0-{}", cfg_.max_transition_s));
    cycle_.clear();
    apply_weather(std::string(weather), transition_s, clock_());
    return {};
}

Status WorldStateService::set_weather_cycle(std::vector<WeatherStage> stages) {
    if (stages.size() > 64) return invalid("a weather cycle has at most 64 stages");
    default_transitions(stages, cfg_.max_transition_s);
    for (const auto& s : stages)
        if (Status e = check_stage(s); !e) return e;
    if (stages.empty() && cycle_.empty()) return {};  // no cycle to stop: nothing changes
    const std::int64_t now = clock_();
    cycle_ = std::move(stages);
    stage_ = 0;
    stage_started_ = now;
    if (cycle_.empty()) {
        // Stopping keeps the current weather; it is still a change of state.
        changed("gameplay.world.weather_changed", Value::map({{"weather", weather_}, {"previous_weather", previous_}, {"transition_s", transition_s_},
                                                              {"cycle", false}}));
        return {};
    }
    apply_weather(cycle_[0].weather, cycle_[0].transition_s, now);
    return {};
}

Status WorldStateService::set_density(std::string_view channel, double value) {
    if (caps_.density_channels.empty()) return unsupported("the runtime publishes no density channels");
    auto it = density_.find(std::string(channel));
    if (it == density_.end()) return unsupported("density channel '" + std::string(channel.substr(0, 32)) + "' is not supported");
    if (!std::isfinite(value) || value < 0 || value > 1) return invalid("density values must be 0-1");
    if (it->second == value) return {};
    it->second = value;
    changed("gameplay.world.density_changed", Value::map({{"channel", it->first}, {"value", value}}));
    return {};
}

bool WorldStateService::update() {
    if (cycle_.empty()) return false;
    const std::int64_t now = clock_();
    std::int64_t total = 0;
    for (const auto& s : cycle_) total += s.duration_s * 1000;
    // After a long pause skip whole cycles instead of replaying them.
    if (now - stage_started_ >= total * 2) stage_started_ += ((now - stage_started_) / total - 1) * total;
    std::size_t steps = 0;
    while (now - stage_started_ >= cycle_[stage_].duration_s * 1000 && steps < 2 * cycle_.size()) {
        stage_started_ += cycle_[stage_].duration_s * 1000;
        stage_ = (stage_ + 1) % cycle_.size();
        ++steps;
    }
    if (steps == 0) return false;
    const WeatherStage& s = cycle_[stage_];
    if (s.weather == weather_) return false;
    apply_weather(s.weather, s.transition_s, now);
    return true;
}

Value to_value(const WorldSnapshot& s) {
    Value density{Value::Map{}};
    for (const auto& [k, v] : s.density) density.set(k, v);
    return Value::map({{"revision", static_cast<std::int64_t>(s.revision)},
                       {"at", s.at},
                       {"clock", Value::map({{"day", s.clock.day}, {"hour", s.clock.hour}, {"minute", s.clock.minute}, {"second", s.clock.second},
                                             {"time_scale", s.clock.time_scale}, {"frozen", s.clock.frozen}})},
                       {"weather", s.weather},
                       {"previous_weather", s.previous_weather},
                       {"weather_changed_at", s.weather_changed_at},
                       {"transition_s", s.transition_s},
                       {"weather_cycle", s.weather_cycle},
                       {"density", std::move(density)}});
}

} // namespace msix::gameplay
