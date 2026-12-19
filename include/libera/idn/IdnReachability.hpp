#pragma once

#include <cstddef>
#include <cstdint>

namespace libera::idn {

enum class ServicePresence { Unknown, Present, Missing };

// The four-byte IDN packet header has already been checked. Only a complete
// service map can tell us that one output disappeared from a reachable unit.
inline ServicePresence servicePresence(const std::uint8_t* map, std::size_t length,
                                       unsigned int serviceId) {
    if (!map || !serviceId || serviceId > 255 || length < 4) return ServicePresence::Unknown;
    const std::size_t header = map[0], stride = map[1], relays = map[2], count = map[3];
    if (header < 4 || stride < 24 || header + stride * (relays + count) > length) {
        return ServicePresence::Unknown;
    }
    bool found = false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto* entry = map + header + (relays + i) * stride;
        if (!entry[0] || !entry[1]) return ServicePresence::Unknown;
        if (entry[0] == serviceId && entry[1] == 0x80) found = true;
    }
    return found ? ServicePresence::Present : ServicePresence::Missing;
}

// Don't flash an error on one partial discovery pass. A timeout provides
// no evidence about an individual service. Host ping handles network loss.
inline unsigned updateServiceMisses(unsigned misses, ServicePresence presence) {
    if (presence == ServicePresence::Present) return 0;
    if (presence == ServicePresence::Missing && misses < 2) return misses + 1;
    return misses;
}


// A single missed packet must not disconnect an otherwise healthy output.
inline constexpr unsigned reachabilityFailureThreshold = 3;

inline bool endpointReachable(unsigned missedDiscoveries, int failedPings,
                              bool pingVerified, bool discoveryStale) {
    if (missedDiscoveries >= reachabilityFailureThreshold) return false;
    // Some receivers do not implement ping. Require stale discovery before
    // treating unanswered, never-verified pings as evidence of disconnection.
    return failedPings < static_cast<int>(reachabilityFailureThreshold) ||
           (!pingVerified && !discoveryStale);
}
}
