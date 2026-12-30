// World state (C009): the server's clock, weather and ambient population density.
//
// The server owns these values; clients receive snapshots and a runtime presents what it
// can. A runtime publishes what it supports as WorldCapabilities (weather names, density
// channels); a value outside them is refused as "unsupported", the same rule as
// appearance capabilities. Density values are multipliers from 0 to 1 of the runtime's own
// default population; how a runtime maps them is its own, separately qualified behaviour.
//
// State is kept in memory: a restarted server starts again from WorldConfig.
// Threading: one owner thread (the server's main loop), like the resource manager.
#pragma once

#include "msix/gameplay/common.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace msix::gameplay {

/// What a runtime can present.
struct WorldCapabilities {
    std::set<std::string> weathers;          ///< Weather names (1-32 of a-z, 0-9, '.', '_', '-'); empty: no weather
    std::set<std::string> density_channels;  ///< e.g. "pedestrians", "traffic", "parked_vehicles"; empty: no density
    bool clock = false;                      ///< The runtime can show the server's time of day

    /// {"weathers":[...], "density_channels":[...], "clock":true}; unknown keys are refused.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<WorldCapabilities> from_value(const Value& v);
    [[nodiscard]] MSIX_GAMEPLAY_API Value to_value() const;
};

/// One step of a weather cycle.
struct WeatherStage {
    std::string weather;
    std::int64_t duration_s = 600;    ///< 10 s to 7 days
    std::int64_t transition_s = -1;   ///< 0 to WorldConfig::max_transition_s; -1: 30 s, or the maximum if lower
};

struct WorldConfig {
    std::int64_t start_hour = 12, start_minute = 0;
    /// Game seconds per real second (0.001-3600). 1 is real time; 30 makes a game day last
    /// 48 real minutes.
    double time_scale = 1.0;
    bool time_frozen = false;
    std::string weather;                      ///< Initial weather ("" = none set)
    std::vector<WeatherStage> weather_cycle;  ///< Optional rotation, at most 64 stages; runs from the start
    std::map<std::string, double> density;    ///< Initial values; channels not listed start at 1
    std::int64_t max_transition_s = 600;      ///< 0-3600
};

struct WorldClock {
    std::int64_t day = 0;                     ///< Whole game days since the server started
    std::int64_t hour = 0, minute = 0, second = 0;
    double time_scale = 1.0;
    bool frozen = false;
};

struct WorldSnapshot {
    std::uint64_t revision = 0;               ///< Changes with every change below except the clock's own progress
    std::int64_t at = 0;                      ///< Unix ms the snapshot was taken
    WorldClock clock;
    std::string weather, previous_weather;    ///< previous_weather: what the transition starts from
    std::int64_t weather_changed_at = 0;      ///< Unix ms
    std::int64_t transition_s = 0;
    bool weather_cycle = false;               ///< A weather cycle is running
    std::map<std::string, double> density;    ///< Every supported channel
};

class WorldStateService {
public:
    /// Checks the configuration against the capabilities.
    [[nodiscard]] MSIX_GAMEPLAY_API static Result<std::unique_ptr<WorldStateService>> create(WorldCapabilities capabilities, WorldConfig config,
                                                                                             Clock clock = {}, EventSink events = {});
    MSIX_GAMEPLAY_API ~WorldStateService();
    WorldStateService(const WorldStateService&) = delete;
    WorldStateService& operator=(const WorldStateService&) = delete;

    [[nodiscard]] MSIX_GAMEPLAY_API WorldSnapshot snapshot() const;
    [[nodiscard]] std::uint64_t revision() const { return revision_; }
    [[nodiscard]] const WorldCapabilities& capabilities() const { return caps_; }

    /// Sets the time of day (the day count stays).
    MSIX_GAMEPLAY_API Status set_time(std::int64_t hour, std::int64_t minute, std::int64_t second = 0);
    MSIX_GAMEPLAY_API Status set_time_scale(double scale);
    MSIX_GAMEPLAY_API Status freeze_time(bool frozen);
    /// Sets the weather now and stops a running cycle. Unsupported names are refused.
    MSIX_GAMEPLAY_API Status set_weather(std::string_view weather, std::int64_t transition_s = 0);
    /// Starts a weather cycle from its first stage (an empty list stops the cycle).
    MSIX_GAMEPLAY_API Status set_weather_cycle(std::vector<WeatherStage> stages);
    /// Sets one density channel (0-1).
    MSIX_GAMEPLAY_API Status set_density(std::string_view channel, double value);
    /// Advances the weather cycle; call from the server loop. True when the state changed.
    MSIX_GAMEPLAY_API bool update();

    /// Where events go: gameplay.world.time_changed, .weather_changed, .density_changed,
    /// and gameplay.world.changed (the full snapshot) after each of them.
    MSIX_GAMEPLAY_API void set_event_sink(EventSink sink);

private:
    WorldStateService(WorldCapabilities caps, WorldConfig cfg, Clock clock, EventSink events);
    [[nodiscard]] double game_seconds(std::int64_t now) const;
    void rebase(std::int64_t now);
    void apply_weather(std::string weather, std::int64_t transition_s, std::int64_t now);
    void changed(std::string_view event, const Value& payload);
    Status check_stage(const WeatherStage& s) const;

    WorldCapabilities caps_;
    WorldConfig cfg_;
    Clock clock_;
    EventSink events_;
    std::uint64_t revision_ = 1;
    // Clock: game seconds at base_ms_; progresses with time_scale_ unless frozen_.
    double base_game_s_ = 0;
    std::int64_t base_ms_ = 0;
    double scale_ = 1.0;
    bool frozen_ = false;
    // Weather.
    std::string weather_, previous_;
    std::int64_t weather_at_ = 0, transition_s_ = 0;
    std::vector<WeatherStage> cycle_;
    std::size_t stage_ = 0;
    std::int64_t stage_started_ = 0;
    std::map<std::string, double> density_;
};

/// A snapshot as a script value: {revision, at, clock = {day, hour, minute, second,
/// time_scale, frozen}, weather, previous_weather, weather_changed_at, transition_s,
/// weather_cycle, density = {channel = value}}.
[[nodiscard]] MSIX_GAMEPLAY_API Value to_value(const WorldSnapshot& s);

} // namespace msix::gameplay
