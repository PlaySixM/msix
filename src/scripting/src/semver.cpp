// Semantic versions and version requirements.
#include "msix/scripting/manifest.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <string>

namespace msix::script {
namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool parse_number(std::string_view s, std::uint32_t& out) {
    if (s.empty() || s.size() > 9) return false;
    if (s.size() > 1 && s.front() == '0') return false; // no leading zeros (semver)
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc{} && p == s.data() + s.size();
}

/// Parses "1", "1.2" or "1.2.3[-pre][+build]"; `parts` receives how many numbers were given.
bool parse_partial(std::string_view text, Version& v, int& parts) {
    text = trim(text);
    if (const auto plus = text.find('+'); plus != std::string_view::npos) text = text.substr(0, plus);
    std::string_view core = text;
    if (const auto dash = text.find('-'); dash != std::string_view::npos) {
        core = text.substr(0, dash);
        v.prerelease = std::string(text.substr(dash + 1));
        if (v.prerelease.empty()) return false;
        for (char c : v.prerelease)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-')) return false;
    }
    std::uint32_t* fields[3] = {&v.major, &v.minor, &v.patch};
    parts = 0;
    std::size_t start = 0;
    while (true) {
        if (parts == 3) return false;
        const auto dot = core.find('.', start);
        const auto piece = core.substr(start, dot == std::string_view::npos ? core.npos : dot - start);
        if (!parse_number(piece, *fields[parts])) return false;
        ++parts;
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return parts >= 1;
}

int compare_prerelease(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return a.empty() == b.empty() ? 0 : (a.empty() ? 1 : -1); // release > pre-release
    std::size_t i = 0, j = 0;
    while (i <= a.size() && j <= b.size()) {
        const auto ea = std::min(a.find('.', i), a.size());
        const auto eb = std::min(b.find('.', j), b.size());
        const std::string_view pa(a.data() + i, ea - i), pb(b.data() + j, eb - j);
        std::uint64_t na = 0, nb = 0;
        const bool da = !pa.empty() && std::from_chars(pa.data(), pa.data() + pa.size(), na).ptr == pa.data() + pa.size();
        const bool db = !pb.empty() && std::from_chars(pb.data(), pb.data() + pb.size(), nb).ptr == pb.data() + pb.size();
        if (da && db) {
            if (na != nb) return na < nb ? -1 : 1;
        } else if (da != db) {
            return da ? -1 : 1; // numeric identifiers sort before alphanumeric ones
        } else if (pa != pb) {
            return pa < pb ? -1 : 1;
        }
        i = ea + 1;
        j = eb + 1;
        const bool end_a = ea >= a.size(), end_b = eb >= b.size();
        if (end_a || end_b) return end_a == end_b ? 0 : (end_a ? -1 : 1);
    }
    return 0;
}

} // namespace

Result<Version> Version::parse(std::string_view text) {
    Version v;
    int parts = 0;
    if (!parse_partial(text, v, parts) || parts != 3)
        return Status{ErrorCode::InvalidArgument, "invalid version '" + std::string(text) + "' (expected MAJOR.MINOR.PATCH)"};
    return v;
}

std::string Version::to_string() const {
    std::string s = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
    if (!prerelease.empty()) s += "-" + prerelease;
    return s;
}

int Version::compare(const Version& o) const noexcept {
    if (major != o.major) return major < o.major ? -1 : 1;
    if (minor != o.minor) return minor < o.minor ? -1 : 1;
    if (patch != o.patch) return patch < o.patch ? -1 : 1;
    return compare_prerelease(prerelease, o.prerelease);
}

Result<VersionRequirement> VersionRequirement::parse(std::string_view text) {
    VersionRequirement r;
    r.text_ = std::string(trim(text));
    if (r.text_.empty()) return Status{ErrorCode::InvalidArgument, "empty version requirement"};
    std::size_t start = 0;
    const std::string_view all = r.text_;
    while (true) {
        const auto comma = all.find(',', start);
        std::string_view item = trim(all.substr(start, comma == std::string_view::npos ? all.npos : comma - start));
        Term t;
        if (item == "*") {
            t.op = Op::Any;
        } else {
            if (item.starts_with(">=")) { t.op = Op::Ge; item.remove_prefix(2); }
            else if (item.starts_with("<=")) { t.op = Op::Le; item.remove_prefix(2); }
            else if (item.starts_with(">")) { t.op = Op::Gt; item.remove_prefix(1); }
            else if (item.starts_with("<")) { t.op = Op::Lt; item.remove_prefix(1); }
            else if (item.starts_with("=")) { t.op = Op::Eq; item.remove_prefix(1); }
            else if (item.starts_with("^")) { t.op = Op::Caret; item.remove_prefix(1); }
            else if (item.starts_with("~")) { t.op = Op::Tilde; item.remove_prefix(1); }
            else t.op = Op::Caret; // a bare version means ^version, as in Cargo. Unlike Cargo, a
                                  // missing minor counts as 0: ~1 is ~1.0 and ^0 is ^0.0.
            int parts = 0;
            if (!parse_partial(item, t.version, parts))
                return Status{ErrorCode::InvalidArgument, "invalid version requirement '" + r.text_ + "'"};
        }
        r.terms_.push_back(std::move(t));
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return r;
}

bool VersionRequirement::matches(const Version& v) const {
    // Pre-releases only match terms that name a pre-release of the same major.minor.patch.
    if (!v.prerelease.empty()) {
        bool named = false;
        for (const auto& t : terms_)
            if (!t.version.prerelease.empty() && t.version.major == v.major && t.version.minor == v.minor &&
                t.version.patch == v.patch)
                named = true;
        if (!named) return false;
    }
    for (const auto& t : terms_) {
        const int c = v.compare(t.version);
        bool ok = true;
        switch (t.op) {
        case Op::Any: ok = true; break;
        case Op::Eq: ok = c == 0; break;
        case Op::Gt: ok = c > 0; break;
        case Op::Ge: ok = c >= 0; break;
        case Op::Lt: ok = c < 0; break;
        case Op::Le: ok = c <= 0; break;
        case Op::Caret:
            ok = c >= 0 && (t.version.major != 0 ? v.major == t.version.major
                                                 : (v.major == 0 && v.minor == t.version.minor));
            break;
        case Op::Tilde: ok = c >= 0 && v.major == t.version.major && v.minor == t.version.minor; break;
        }
        if (!ok) return false;
    }
    return true;
}

} // namespace msix::script
