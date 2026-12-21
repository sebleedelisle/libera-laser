#include "../src/liberaprotocol/SendTiming.hpp"

#include <iostream>

int main() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using libera::liberaprotocol::detail::nextSendDeadline;
    const auto start = Clock::time_point{} + 10s;
    const auto period = std::chrono::duration_cast<Clock::duration>(20500us);
    auto deadline = nextSendDeadline({}, start, start + 2ms, 615, 30000);
    if (deadline != start + period) {
        std::cerr << "First frame did not start a new schedule\n";
        return 1;
    }

    // Reproduce the measured lateness without depending on OS timer precision.
    for (int i = 0; i < 1000; ++i) {
        deadline = nextSendDeadline(deadline, deadline + 240us, deadline + 740us, 615, 30000);
    }
    if (deadline != start + 1001 * period) {
        std::cerr << "Send overhead accumulated in the playback clock\n";
        return 1;
    }

    const auto changed = nextSendDeadline(deadline, deadline, deadline + 1ms, 500, 20000);
    const auto raw = nextSendDeadline(changed, changed, changed + 1ms, 4096, 32000);
    if (changed != deadline + 25ms || raw != changed + 128ms) {
        std::cerr << "Point count or rate change ignored\n";
        return 1;
    }

    for (const auto delay : {25ms, 200ms}) {
        const auto completed = raw + delay;
        if (nextSendDeadline(raw, completed, completed, 750, 30000) != completed + 25ms) {
            std::cerr << "Stall would trigger a catch-up burst\n";
            return 1;
        }
    }
    // On Windows the first 4,096 points previously took about 9 ms to write.
    const auto rawPeriod = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(4096.0 / 30000));
    if (nextSendDeadline({}, start, start + 9ms, 4096, 30000) != start + rawPeriod ||
        nextSendDeadline(raw, raw + 50ms, raw + 59ms, 750, 30000) != raw + 75ms ||
        nextSendDeadline(raw, raw, raw + 40ms, 750, 30000) != raw + 65ms) {
        std::cerr << "Write time incorrectly shifted the schedule after startup or a stall\n";
        return 1;
    }
    if (nextSendDeadline({}, raw + 1ms, raw + 1ms, 750, 30000) != raw + 26ms ||
        nextSendDeadline(raw, raw, raw, 0, 30000) != Clock::time_point{} ||
        nextSendDeadline(raw, raw, raw, 750, 0) != Clock::time_point{}) {
        std::cerr << "Idle or empty batch retained a stale deadline\n";
        return 1;
    }
    return 0;
}
