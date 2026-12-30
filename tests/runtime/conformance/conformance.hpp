// MSix runtime ABI 0.1 conformance suite: public interface.
//
// run() opens the provider through `open` once per scenario, on the calling thread (which
// becomes the presentation thread), drives it through the raw C tables (bypassing the SDK's
// own guards, so invalid input really reaches the provider) and checks the specification.
// Scenarios that need host actions use msix.test.control; when the provider does not offer
// it, or returns E_UNSUPPORTED for an action, the scenario is reported as skipped.
#pragma once

#include "msix/runtime/msix_rt_abi.h"

#include <cstdio>
#include <string>
#include <vector>

namespace msix::rt::conformance {

enum class Outcome { pass, fail, skip };

struct CaseResult {
    std::string id;
    std::string title;
    Outcome outcome = Outcome::pass;
    std::string detail; ///< first failure, or the reason for a skip
    int checks = 0;
    bool capability_absent = false; ///< skipped because the provider does not offer the capability
};

struct Report {
    std::string provider_name;
    std::string provider_version;
    std::vector<CaseResult> cases;
    int passed = 0, failed = 0, skipped = 0;
    int skipped_capability_absent = 0; ///< skips for optional capabilities the provider does not claim
    bool multiplayer_basic = false; ///< msix.entity.remote + msix.input.intent offered
};

struct Options {
    std::string filter; ///< run only scenarios whose id starts with this prefix
};

/// Runs every scenario. Call on the thread that should be the presentation thread.
Report run(msix_rt_provider_open_fn open, const Options& options = {});

void print(const Report& report, std::FILE* out);
std::string to_json(const Report& report);

} // namespace msix::rt::conformance
