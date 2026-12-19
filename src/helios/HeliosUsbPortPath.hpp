#pragma once

#include "libusb.h"

#include <array>
#include <cstdint>
#include <string>

namespace libera::helios::detail {

// Port chains are relative to a root hub. Include the bus so that identical
// hubs on different buses cannot share a controller or a cached DAC name.
inline std::string formatHeliosUsbPortPath(std::uint8_t bus, const std::uint8_t* ports,
                                           int depth, std::uint8_t address) {
    if (depth <= 0) {
        // Keep the existing fallback for backends without port information.
        return "bus" + std::to_string(bus) + "-dev" + std::to_string(address);
    }

    // Match Linux USB paths (e.g. 3-1.2). The device address can change on
    // reconnect, so only use it when the physical path is unavailable.
    std::string path = std::to_string(bus);
    for (int i = 0; i < depth; ++i) {
        path += (i == 0 ? '-' : '.');
        path += std::to_string(ports[i]);
    }
    return path;
}

inline std::string heliosUsbPortPath(libusb_device* device) {
    if (!device) {
        return "unknown";
    }

    std::array<std::uint8_t, 8> ports{};
    const int depth = libusb_get_port_numbers(device, ports.data(), static_cast<int>(ports.size()));
    return formatHeliosUsbPortPath(libusb_get_bus_number(device), ports.data(), depth,
                                   libusb_get_device_address(device));
}

} // namespace libera::helios::detail
