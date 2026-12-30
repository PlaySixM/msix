// Network statistics from the MSix transport (msix_transport) for server monitoring.
// Header-only: include it only in a program that links both msix::server and
// msix::transport. The transport is used as is; nothing in it changes.
//
//   msix::server::TransportStatsProvider network(transport);
//   options.network = &network;
#pragma once

#include "msix/server/providers.hpp"
#include "msix/transport/transport.hpp"

namespace msix::server {

class TransportStatsProvider final : public INetworkStatsProvider {
public:
    explicit TransportStatsProvider(const net::Transport& transport) : t_(transport) {}
    NetworkStats network_stats() override {
        const net::TransportStats s = t_.stats();
        NetworkStats n;
        n.active_connections = s.active_connections;
        n.pending_connections = s.pending_connections;
        n.accepted_total = s.total_accepted;
        n.rejected_total = s.total_rejected;
        n.timeouts_total = s.total_timeouts;
        n.rate_limited_total = s.total_rate_limited;
        n.bytes_sent = s.totals.payload_bytes_sent;
        n.bytes_received = s.totals.payload_bytes_received;
        n.messages_sent = s.totals.messages_sent_reliable + s.totals.messages_sent_unreliable;
        n.messages_received = s.totals.messages_received_reliable + s.totals.messages_received_unreliable;
        return n;
    }

private:
    const net::Transport& t_;
};

} // namespace msix::server
