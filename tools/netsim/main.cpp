// msix_netsim: standalone network condition simulator (same options as `msix_bench netsim`).
#include "common.hpp"
#include "roles.hpp"

int main(int argc, char** argv) { return msix::bench::run_netsim(msix::bench::Args(argc, argv, 1)); }
