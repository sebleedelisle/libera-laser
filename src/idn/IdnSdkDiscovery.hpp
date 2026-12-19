#pragma once

#include "../../libs/helios_dac/sdk/cpp/HeliosDac.h"

#include <memory>
#include <string>
#include <unordered_set>

namespace libera::idn {

// GetName is the SDK's only public link from a network slot to a service.
// Count repeated names too, since the SDK truncates them to 31 bytes.
using SdkServiceNames = std::unordered_multiset<std::string>;

inline bool coversServices(HeliosDac& sdk, std::size_t count, SdkServiceNames missing) {
    for (unsigned int i = 0; i < count && !missing.empty(); ++i) {
        char name[32]{};
        if (sdk.GetIsClosed(i) != 0 || sdk.GetName(i, name) != HELIOS_SUCCESS) {
            continue;
        }
        const auto found = missing.find(name);
        if (found != missing.end()) {
            missing.erase(found);
        }
    }
    return missing.empty();
}

// A normal SDK rescan skips every service on a unit it already knows.
// Only open a fresh list when raw discovery has found missing outputs.
// Live controllers retain their original shared SDK and its slot numbering.
inline bool refreshMissingServices(std::shared_ptr<HeliosDac>& sdk,
                                   std::size_t& count,
                                   const SdkServiceNames& advertised) {
    if (coversServices(*sdk, count, advertised)) {
        return false;
    }

    auto candidate = std::make_shared<HeliosDac>();
    const int found = candidate->OpenDevicesOnlyNetwork();
    if (found <= 0 || !coversServices(*candidate, found, advertised)) {
        // A partial discovery response must not displace the current list.
        return false;
    }
    sdk = std::move(candidate);
    count = static_cast<std::size_t>(found);
    return true;
}

} // namespace libera::idn
