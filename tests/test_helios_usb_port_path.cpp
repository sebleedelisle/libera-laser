#include "../src/helios/HeliosUsbPortPath.hpp"

#include <iostream>
#include <set>

using libera::helios::detail::formatHeliosUsbPortPath;

int main() {
    // Two four-port hubs, both plugged into port 1 of different root hubs.
    // A bus-less path would collapse the eight DACs into four cache entries.
    std::set<std::string> paths;
    for (std::uint8_t port = 1; port <= 4; ++port) {
        const std::uint8_t ports[] = {1, port};
        paths.insert(formatHeliosUsbPortPath(3, ports, 2, port + 7));
        paths.insert(formatHeliosUsbPortPath(5, ports, 2, port + 2));
    }
    if (paths != std::set<std::string>{"3-1.1", "3-1.2", "3-1.3", "3-1.4",
                                       "5-1.1", "5-1.2", "5-1.3", "5-1.4"}) {
        std::cerr << "Expected eight distinct bus-qualified Helios paths\n";
        return 1;
    }

    const std::uint8_t nested[] = {1, 12, 3};
    if (formatHeliosUsbPortPath(3, nested, 3, 10) != "3-1.12.3" ||
        formatHeliosUsbPortPath(3, nested, 3, 42) != "3-1.12.3" ||
        formatHeliosUsbPortPath(3, nested, 1, 10) != "3-1") {
        std::cerr << "Physical paths must survive device address changes\n";
        return 1;
    }

    if (formatHeliosUsbPortPath(3, nullptr, 0, 10) != "bus3-dev10" ||
        formatHeliosUsbPortPath(5, nullptr, LIBUSB_ERROR_OVERFLOW, 10) != "bus5-dev10" ||
        libera::helios::detail::heliosUsbPortPath(nullptr) != "unknown") {
        std::cerr << "Expected bus and device fallback when ports are unavailable\n";
        return 1;
    }
    return 0;
}
