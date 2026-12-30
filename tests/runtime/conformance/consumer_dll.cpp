// The conformance suite as an in-host consumer module (topology T1, msix_rt_bootstrap.h):
// a host's bootstrap attaches it and the whole suite runs inside the host process, on the
// host's presentation thread. consumer-args: "json=<path>" writes the report.
#include "conformance.hpp"

#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/sdk/consumer.hpp"

#include <cstdio>
#include <fstream>
#include <string>

MSIX_RT_EXTERN_C __declspec(dllexport) msix_rt_result MSIX_RT_CALL
msix_rt_consumer_attach(const msix_rt_attach_info* info, void** out_session) MSIX_RT_NOEXCEPT {
    try {
        if (!info || !out_session || info->struct_size < sizeof(msix_rt_attach_info) || !info->open)
            return MSIX_RT_E_INVALID_ARGUMENT;
        *out_session = nullptr;
        const auto report = msix::rt::conformance::run(info->open);
        msix::rt::conformance::print(report, stdout);
        const std::string args(msix::rt::to_view(info->args));
        const auto pos = args.find("json=");
        if (pos != std::string::npos)
            std::ofstream(args.substr(pos + 5)) << msix::rt::conformance::to_json(report) << '\n';
        std::fflush(stdout);
        return MSIX_RT_OK;
    } catch (...) {
        return MSIX_RT_E_INTERNAL;
    }
}

MSIX_RT_EXTERN_C __declspec(dllexport) void MSIX_RT_CALL msix_rt_consumer_detach(void*) MSIX_RT_NOEXCEPT {}
