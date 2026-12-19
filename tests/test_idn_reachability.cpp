#include <libera/idn/IdnReachability.hpp>

#include <iostream>

using namespace libera::idn;

int main() {
    // Extended header, one relay and two laser outputs. The relay shares
    // the missing DAC's ID and must never count as an available output.
    constexpr std::size_t header = 5;
    constexpr std::size_t stride = 25;
    std::uint8_t map[header + 3 * stride]{header, stride, 1, 2};
    map[header] = 4;
    map[header + 1] = 0x80;
    map[header + stride] = 1;
    map[header + stride + 1] = 0x80;
    map[header + 2 * stride] = 8;
    map[header + 2 * stride + 1] = 0x80;

    const auto missing = servicePresence(map, sizeof(map), 4);
    if (missing != ServicePresence::Missing ||
        servicePresence(map, sizeof(map), 8) != ServicePresence::Present) {
        std::cerr << "Only the missing service should be reported offline\n";
        return 1;
    }

    const auto truncated = servicePresence(map, sizeof(map) - 1, 4);
    if (truncated != ServicePresence::Unknown ||
        servicePresence(map, sizeof(map), 0) != ServicePresence::Unknown) {
        std::cerr << "An incomplete map or unknown service ID must be ignored\n";
        return 1;
    }

    // A lost reply provides no new evidence. Two complete maps confirm
    // the loss and the first positive reply clears it on reconnection.
    unsigned misses = updateServiceMisses(0, missing);
    if (misses != 1 || updateServiceMisses(misses, truncated) != 1) {
        std::cerr << "Only complete maps should count towards the offline threshold\n";
        return 1;
    }
    misses = updateServiceMisses(misses, missing);
    map[header + stride] = 4;
    if (misses != 2 || updateServiceMisses(misses, missing) != 2 ||
        updateServiceMisses(misses, servicePresence(map, sizeof(map), 4)) != 0) {
        std::cerr << "Expected a stable offline state until the DAC returns\n";
        return 1;
    }

    const std::uint8_t empty[]{4, 24, 0, 0};
    const std::uint8_t invalid[]{4, 0, 0, 0};
    if (servicePresence(empty, sizeof(empty), 4) != ServicePresence::Missing ||
        servicePresence(invalid, sizeof(invalid), 4) != ServicePresence::Unknown) {
        std::cerr << "A valid empty map must be distinguished from a malformed one\n";
        return 1;
    }
    return 0;
}
