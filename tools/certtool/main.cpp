// msix_certtool: certificate and server-list administration for MSix operators.
// Uses only the public msix_transport API (it is itself an external consumer of the DLL).
//
//   msix_certtool create   [--subject CN=name] [--days 365] [--store user|machine]
//   msix_certtool list     [--store user|machine] [--subject text]
//   msix_certtool show     --thumbprint <sha1> [--store user|machine]
//   msix_certtool remove   --thumbprint <sha1> [--store user|machine]
//   msix_certtool keygen   --private <file> --public <file>
//   msix_certtool sign     --key <private key file> --servers <tsv file> --out <file> [--valid-hours 6] [--force]
//   msix_certtool verify   --key <public key file> --list <file>
//
// Servers file for `sign`: one server per line, tab-separated:
//   <name> <TAB> <host> <TAB> <port> <TAB> <sha256>[,<sha256 next certificate>]
// Lines starting with '#' are comments.
#include "msix/transport/msix_transport.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace msix::net;

namespace {

std::map<std::string, std::string> parse_args(int argc, char** argv) {
    std::map<std::string, std::string> m;
    for (int i = 2; i < argc; ++i) {
        std::string k = argv[i];
        if (k.rfind("--", 0) != 0) continue;
        // A flag without a value (e.g. --force) must not swallow the next option.
        const bool has_value = i + 1 < argc && std::string_view(argv[i + 1]).rfind("--", 0) != 0;
        m[k.substr(2)] = has_value ? argv[++i] : "";
    }
    return m;
}

std::string get(const std::map<std::string, std::string>& m, const std::string& k, const std::string& def = "") {
    auto it = m.find(k);
    return it == m.end() ? def : it->second;
}

CertificateStore store_of(const std::map<std::string, std::string>& m) {
    return get(m, "store", "user") == "machine" ? CertificateStore::LocalMachine : CertificateStore::CurrentUser;
}

std::string iso(std::int64_t unix) {
    std::time_t t = static_cast<std::time_t>(unix);
    std::tm tm{};
    gmtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%SZ", &tm);
    return buf;
}

void print(const certificates::CertificateInfo& i) {
    const auto now = discovery::unix_now();
    const auto st = certificates::check_validity(i, now);
    std::printf("thumbprint   %s\nsha256       %s\nsubject      %s\nvalid        %s .. %s (%s)\nprivate key  %s\n",
                i.thumbprint.c_str(), i.fingerprint.to_string().c_str(), i.subject.c_str(), iso(i.not_before).c_str(),
                iso(i.not_after).c_str(),
                st == ErrorCode::None ? "valid" : st == ErrorCode::Expired ? "EXPIRED" : "NOT YET VALID",
                i.has_private_key ? "yes" : "NO");
}

bool read_file(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return true;
}

int fail(const char* what, ErrorCode e) {
    std::fprintf(stderr, "%s: %s\n", what, std::string(to_string(e)).c_str());
    return 1;
}

int usage() {
    std::fprintf(stderr,
                 "usage: msix_certtool <create|list|show|remove|keygen|sign|verify> [options]\n"
                 "see docs/SECURITY.md for the full workflow\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string cmd = argv[1];
    const auto a = parse_args(argc, argv);

    if (cmd == "create") {
        certificates::SelfSignedOptions o;
        o.subject = get(a, "subject", "CN=msix-server");
        o.valid_for = std::chrono::hours(24 * std::stoll(get(a, "days", "365")));
        o.store = store_of(a);
        auto r = certificates::create_self_signed(o);
        if (!r) return fail("create", r.error());
        print(r.value());
        std::printf("\nConfigure the server with SecurityConfig::certificate_thumbprint = \"%s\"\n"
                    "and publish the sha256 fingerprint in your signed server list.\n",
                    r.value().thumbprint.c_str());
        return 0;
    }
    if (cmd == "list") {
        for (const auto& i : certificates::list(store_of(a), get(a, "subject"))) {
            print(i);
            std::printf("\n");
        }
        return 0;
    }
    if (cmd == "show") {
        auto r = certificates::find(get(a, "thumbprint"), store_of(a));
        if (!r) return fail("show", r.error());
        print(r.value());
        return 0;
    }
    if (cmd == "remove") {
        const auto st = certificates::remove(get(a, "thumbprint"), store_of(a));
        if (st != ErrorCode::None) return fail("remove", st);
        std::printf("removed %s and its private key\n", get(a, "thumbprint").c_str());
        return 0;
    }
    if (cmd == "keygen") {
        auto k = discovery::generate_signing_key();
        if (!k) return fail("keygen", k.error());
        std::ofstream(get(a, "private")) << k.value().private_key << '\n';
        std::ofstream(get(a, "public")) << k.value().public_key << '\n';
        std::printf("private key -> %s (keep it on the discovery service only)\npublic key  -> %s (ship it with clients)\n",
                    get(a, "private").c_str(), get(a, "public").c_str());
        return 0;
    }
    if (cmd == "sign") {
        std::string key, servers;
        if (!read_file(get(a, "key"), key) || !read_file(get(a, "servers"), servers)) return fail("sign: cannot read input", ErrorCode::InvalidArgument);
        discovery::ServerList list;
        list.issued = discovery::unix_now();
        // Lists bound the revocation window (docs/SECURITY.md R4): 6 h by default, more
        // than 24 h only with --force.
        const std::string hours_text = get(a, "valid-hours", "6");
        char* end = nullptr;
        const long long hours = std::strtoll(hours_text.c_str(), &end, 10);
        if (end == hours_text.c_str() || *end != '\0' || hours < 1 || hours > 24 * 366)
            return fail("sign: --valid-hours must be a whole number of hours (1..8784)", ErrorCode::InvalidArgument);
        if (hours > 24 && a.count("force") == 0)
            return fail("sign: --valid-hours above 24 widens the revocation window; add --force to confirm",
                        ErrorCode::InvalidArgument);
        list.expires = list.issued + 3600 * hours;
        std::istringstream in(servers);
        std::string line;
        int n = 0;
        while (std::getline(in, line)) {
            ++n;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> f;
            std::istringstream ls(line);
            std::string cell;
            while (std::getline(ls, cell, '\t')) f.push_back(cell);
            if (f.size() != 4) {
                std::fprintf(stderr, "line %d: expected 4 tab-separated fields\n", n);
                return 1;
            }
            discovery::ServerRecord r;
            r.name = f[0];
            r.endpoint = {f[1], static_cast<std::uint16_t>(std::stoi(f[2]))};
            std::istringstream fps(f[3]);
            while (std::getline(fps, cell, ',')) {
                auto fp = CertificateFingerprint::parse(cell);
                if (!fp) {
                    std::fprintf(stderr, "line %d: bad fingerprint '%s'\n", n, cell.c_str());
                    return 1;
                }
                r.fingerprints.push_back(fp.value());
            }
            list.servers.push_back(std::move(r));
        }
        auto signed_text = discovery::sign(list, key);
        if (!signed_text) return fail("sign", signed_text.error());
        std::ofstream(get(a, "out"), std::ios::binary) << signed_text.value();
        std::printf("signed %zu servers, valid until %s -> %s\n", list.servers.size(), iso(list.expires).c_str(),
                    get(a, "out").c_str());
        return 0;
    }
    if (cmd == "verify") {
        std::string key, text;
        if (!read_file(get(a, "key"), key)) return fail("verify: cannot read key", ErrorCode::InvalidArgument);
        std::ifstream f(get(a, "list"), std::ios::binary);
        std::ostringstream s;
        s << f.rdbuf();
        text = s.str();
        auto r = discovery::verify(text, key, discovery::unix_now());
        if (!r) return fail("verify", r.error());
        std::printf("valid list, issued %s, expires %s\n", iso(r.value().issued).c_str(), iso(r.value().expires).c_str());
        for (const auto& srv : r.value().servers) {
            std::printf("  %-24s %s", srv.name.c_str(), srv.endpoint.to_string().c_str());
            for (const auto& fp : srv.fingerprints) std::printf(" %s", fp.to_string().c_str());
            std::printf("\n");
        }
        return 0;
    }
    return usage();
}
