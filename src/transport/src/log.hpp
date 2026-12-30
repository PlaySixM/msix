// Internal logging helper around TransportConfig::log.
#pragma once

#include "msix/transport/config.hpp"

#include <format>
#include <string>
#include <utility>

namespace msix::net::detail {

class Logger {
public:
    Logger() = default;
    Logger(LogSink sink, LogLevel min_level) : sink_(std::move(sink)), min_(min_level) {}

    [[nodiscard]] bool enabled(LogLevel l) const noexcept { return sink_ && l >= min_; }

    template <class... A>
    void write(LogLevel l, std::format_string<A...> fmt, A&&... args) const {
        if (!enabled(l)) return;
        sink_(l, std::format(fmt, std::forward<A>(args)...));
    }
    template <class... A> void trace(std::format_string<A...> f, A&&... a) const { write(LogLevel::Trace, f, std::forward<A>(a)...); }
    template <class... A> void debug(std::format_string<A...> f, A&&... a) const { write(LogLevel::Debug, f, std::forward<A>(a)...); }
    template <class... A> void info(std::format_string<A...> f, A&&... a) const { write(LogLevel::Info, f, std::forward<A>(a)...); }
    template <class... A> void warning(std::format_string<A...> f, A&&... a) const { write(LogLevel::Warning, f, std::forward<A>(a)...); }
    template <class... A> void error(std::format_string<A...> f, A&&... a) const { write(LogLevel::Error, f, std::forward<A>(a)...); }

private:
    LogSink sink_;
    LogLevel min_ = LogLevel::Info;
};

} // namespace msix::net::detail
