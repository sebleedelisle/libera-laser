#define LIBERA_ENABLE_TEST_HOOKS 1
#include "libera/etherdream/EtherDreamController.hpp"
#undef LIBERA_ENABLE_TEST_HOOKS
#include "libera/log/Log.hpp"

#include <iostream>
#include <vector>

namespace libera::etherdream {

class EtherDreamControllerTestAccess {
public:
    // Advance only the log clock, without sleeping or contacting a device.
    static void fail(EtherDreamController& controller, std::errc reason, std::chrono::seconds elapsed) {
        controller.recordConnectFailure(std::make_error_code(reason),
                                        std::chrono::steady_clock::time_point{} + elapsed);
    }
};

} // namespace libera::etherdream

int main() {
    using namespace std::chrono_literals;
    using namespace libera::etherdream;
    using Access = EtherDreamControllerTestAccess;
    EtherDreamController first({"a", "A", "192.0.2.1", 7765});
    EtherDreamController second({"b", "B", "192.0.2.2", 7765});
    std::vector<std::string> lines;
    libera::log::setErrorLogHandler([&](std::string_view line) { lines.emplace_back(line); });
    Access::fail(first, std::errc::timed_out, 0s);
    Access::fail(first, std::errc::host_unreachable, 1s);
    Access::fail(second, std::errc::timed_out, 1s);
    Access::fail(first, std::errc::timed_out, 29s);
    Access::fail(first, std::errc::host_unreachable, 30s);
    Access::fail(first, std::errc::timed_out, 31s);
    const auto errors = first.getErrors();
    const auto reason = first.networkError();

    // An invalid address exercises the actual connect path without opening a socket.
    const EtherDreamControllerInfo changed{"a", "A", "invalid", 7765};
    const auto attempt = first.connect(changed);
    const auto retry = first.connect(changed);
    libera::log::resetLogHandlers();

    if (lines.size() != 4 || lines[0].find("192.0.2.1") == std::string::npos ||
        lines[1].find("192.0.2.2") == std::string::npos ||
        lines[2].find("consecutive_failures 4") == std::string::npos ||
        lines[2].find(std::make_error_code(std::errc::host_unreachable).message()) == std::string::npos ||
        lines[3].find("invalid 7765 consecutive_failures 1") == std::string::npos) {
        std::cerr << "Expected a first failure per target and a single 30-second summary\n";
        for (const auto& line : lines) std::cerr << line << '\n';
        return 1;
    }
    if (errors.size() != 1 || errors.front().count != 5 || !reason || *reason != std::errc::timed_out ||
        first.getStatus() != libera::core::ControllerStatus::Error || attempt || retry) {
        std::cerr << "Suppressed messages must still update the controller diagnostics\n";
        return 1;
    }
    return 0;
}
