// Minimal self-contained test harness (no third-party dependency).
// Each test executable accepts `--list` (prints test names) or a test name to run.
#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace msix::test {

struct Failure : std::exception {
    std::string what_;
    Failure(const char* file, int line, const std::string& msg) {
        std::ostringstream s;
        s << file << ":" << line << ": " << msg;
        what_ = s.str();
    }
    const char* what() const noexcept override { return what_.c_str(); }
};

struct Case {
    const char* name;
    void (*fn)();
};

template <class T>
std::string to_text(const T& v) {
    std::ostringstream os;
    if constexpr (std::is_enum_v<T>)
        os << static_cast<long long>(v);
    else if constexpr (std::is_arithmetic_v<T>)
        os << +v;
    else if constexpr (requires { os << v; })
        os << v;
    else
        os << "?";
    return os.str();
}

inline std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

inline int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--list") {
        for (const auto& c : registry()) std::printf("%s\n", c.name);
        return 0;
    }
    int failed = 0, ran = 0;
    for (const auto& c : registry()) {
        if (argc >= 2 && std::string(argv[1]) != c.name) continue;
        ++ran;
        std::printf("[ RUN  ] %s\n", c.name);
        std::fflush(stdout);
        try {
            c.fn();
            std::printf("[  OK  ] %s\n", c.name);
        } catch (const std::exception& e) {
            ++failed;
            std::printf("[ FAIL ] %s\n         %s\n", c.name, e.what());
        }
        std::fflush(stdout);
    }
    if (ran == 0) {
        std::printf("no test matched\n");
        return 2;
    }
    return failed == 0 ? 0 : 1;
}

} // namespace msix::test

#define MSIX_TEST(name)                                                                                 \
    static void name();                                                                                 \
    static const bool name##_registered = (::msix::test::registry().push_back({#name, &name}), true); \
    static void name()

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) throw ::msix::test::Failure(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

namespace msix::test {
/// Compares within the caller's full expression, so a value read from a temporary
/// (CHECK_EQ(f().value().x, 1)) is still alive while it is compared and printed.
template <class A, class B>
void check_eq(const A& va_, const B& vb_, const char* text, const char* file, int line) {
    if (!(va_ == vb_)) {
        std::ostringstream os_;
        os_ << text << " values: " << ::msix::test::to_text(va_) << " vs " << ::msix::test::to_text(vb_);
        throw ::msix::test::Failure(file, line, os_.str());
    }
}
} // namespace msix::test

#define CHECK_EQ(a, b) ::msix::test::check_eq((a), (b), "CHECK_EQ(" #a ", " #b ")", __FILE__, __LINE__)
