#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace libera::liberaprotocol::detail {

// Schedule from the previous deadline so that waking late and writing to TCP
// don't add extra playback time to every frame or raw point batch.
inline std::chrono::steady_clock::time_point nextSendDeadline(
    std::chrono::steady_clock::time_point previous,
    std::chrono::steady_clock::time_point started,
    std::chrono::steady_clock::time_point completed,
    std::size_t pointCount,
    std::uint32_t pointRate) {
    using Clock = std::chrono::steady_clock;
    if (pointCount == 0 || pointRate == 0) {
        return {};
    }
    const auto playback = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(static_cast<double>(pointCount) / pointRate));

    // The receiver can start playing before the write completes. Count that
    // time even on the first batch and when restarting after a missed slot.
    // If the write itself stalled for a full period, avoid a catch-up burst.
    if (completed - started >= playback) {
        return completed + playback;
    }
    if (previous == Clock::time_point{} || completed - previous >= playback) {
        return started + playback;
    }
    return previous + playback;
}

} // namespace libera::liberaprotocol::detail
