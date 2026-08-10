#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace xui {

// Normalized, version-independent traffic counters. Bytes only; no floats.
// All arithmetic in the pipeline operates on these unsigned 64-bit values.
struct TrafficCounter {
    std::uint64_t up = 0;
    std::uint64_t down = 0;
    std::uint64_t total = 0;
};

// A single 3X-UI client within an inbound. `email` is the stable, unique
// cross-day matching key.
struct ClientTraffic {
    std::string email;
    bool enabled = true;
    TrafficCounter traffic;
};

// One inbound (protocol) on a server.
struct InboundTraffic {
    std::int64_t inbound_id = 0;
    std::string remark;
    std::string protocol;
    bool enabled = true;
    TrafficCounter traffic;
    std::vector<ClientTraffic> clients;
};

// Everything collected from one server in a single run.
struct ServerTraffic {
    std::string server_id;
    std::string server_name;
    std::vector<InboundTraffic> inbounds;
};

}  // namespace xui
