// Entry points of the msix_bench sub-commands.
#pragma once

#include "common.hpp"

namespace msix::bench {

int run_server(const Args& a);
int run_client(const Args& a);
int run_rawudp_server(const Args& a);
int run_rawudp_client(const Args& a);
int run_netsim(const Args& a);
int run_runner(const Args& a, const char* self_path);

} // namespace msix::bench
