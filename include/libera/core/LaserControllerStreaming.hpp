#pragma once

#include <vector>
#include <deque>
#include <functional>
#include <thread>
#include <atomic>
#include <cstdint>
#include <type_traits>
#include <chrono>
#include <optional>
#include <mutex>
#include <utility>
#include <string>
#include <string_view>
#include <unordered_map>
#include "LaserPoint.hpp"
#include "libera/core/ThreadUtils.hpp"
#include "libera/log/Log.hpp"

namespace libera { class System; }

namespace libera::core {

/**
 * @brief Information provided when the controller asks for new points.
 */
struct PointFillRequest {
    /// Minimum number of points the controller needs this cycle.
    std::size_t minimumPointsRequired = 0;

    /// Maximum number of points the controller can accept this cycle.
    std::size_t maximumPointsRequired = 0;

    /// Host-side estimate of when the first point in this batch will reach the mirrors.
    /// (This is advisory; implementations can ignore or use it for scheduling.)
    std::chrono::steady_clock::time_point estimatedFirstPointRenderTime{};

    /// Absolute running counter for emitted points.
    std::uint64_t currentPointIndex = 0;

    /// Internal source-pull requests may return fewer real points instead of
    /// padding with transport fallback blanks.
    bool allowShortRead = false;

    [[nodiscard]] bool needsPoints(std::size_t minPoints) const {
        return (minimumPointsRequired > minPoints) || (maximumPointsRequired > minPoints);
    }
};

struct BufferState {
    int pointsInBuffer = 0;
    int totalBufferPoints = 0;
};

struct LatencyStats {
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double maxMs = 0.0;
    std::size_t sampleCount = 0;
};

struct PointRequestMetrics {
    bool requestRan = false;
    std::size_t requestedMinimum = 0;
    std::size_t requestedMaximum = 0;
    std::size_t generatedPointCount = 0;
    std::size_t finalPointCount = 0;
    std::size_t blankPaddingPointCount = 0;
    std::size_t clampedPointCount = 0;
};

enum class ControllerStatus {
    Good,
    Issues,
    Error
};

enum class ControllerEventSeverity {
    None,
    Warning,
    Error
};

struct ControllerErrorInfo {
    std::string code;
    std::string label;
    std::uint64_t count = 0;
};

struct ControllerRecentEvent {
    ControllerEventSeverity severity = ControllerEventSeverity::None;
    std::string code;
    std::string label;
    std::chrono::milliseconds age{0};
    std::chrono::milliseconds holdTime{0};
};

/**
 * @brief Callback contract for point generation.
 *
 * The callback must:
 * - Append new points to @p outputBuffer using `push_back` / `emplace_back`.
 * - Produce at least `request.minimumPointsRequired` points.
 * - Produce no more than `request.maximumPointsRequired`.
 * - Not call `reserve()` or `resize()` on @p outputBuffer (avoid allocations
 *   inside the realtime path; the framework reserves large buffers up front).
 * - It may produce more than the minimum, up to outputBuffer.capacity().
 *
 * The caller reads outputBuffer.size() after the callback to know how many
 * points were written.
 */
using RequestPointsCallback =
    std::function<void(const PointFillRequest &request,
                       std::vector<LaserPoint> &outputBuffer)>;

/**
 * @brief Base transport utility class for callback-driven point generation.
 *
 * Subclasses are responsible for actually encoding/sending data to hardware.
 * This base class only handles:
 * - Storing a user-provided callback.
 * - Requesting batches of new points via requestPoints().
 * - Accumulating generated points into an internal buffer for later use.
 *
 * LaserController layers shared frame-queue scheduling on top of this base.
 *
 * Threading model:
 * - Base manages a worker thread that calls virtual `run()` until `stop()`.
 * - Derived classes implement `run()` (e.g., poll status, send points).
 * - `running` is an atomic flag checked by the loop.
 */
class LaserControllerStreaming {
public:
    /**
     * @brief Construct the controller and reserve internal buffers.
     *
     * Currently reserves ~30k points for the transmission buffer, which is
     * more than most hardware FIFOs. This avoids most reallocations in practice.
     */
    LaserControllerStreaming();
    virtual ~LaserControllerStreaming();
    /**
     * @brief Install or replace the callback that generates points.
     * @param callback Function object or lambda conforming to RequestPointsCallback.
     */
    void setRequestPointsCallback(const RequestPointsCallback &callback);


    /// Start the worker thread. Called by the framework — not intended for user code.
    void startThread();

    /// Request the worker thread to stop and wait for it to finish. Called by the framework — not intended for user code.
    void stopThread();

    /**
     * @brief Configure the desired output point rate (points per second).
     *
     * The base implementation simply stores the value; subclasses can override
     * to validate, clamp, or immediately propagate the change to hardware.
     */
    virtual void setPointRate(std::uint32_t pointRateValue);

    /**
     * @brief Retrieve the last configured point rate (points per second).
     */
    virtual std::uint32_t getPointRate() const noexcept;

    /// Host-side view of buffered points.
    ///
    /// Point-ingester backends usually expose a projected device-side point
    /// buffer here. Frame-ingester backends may instead expose a shared
    /// host-side virtual backlog derived from accepted frame submissions. When
    /// a live point callback is being adapted into frames, that virtual backlog
    /// also includes points currently staged inside the point-to-frame adapter.
    virtual std::optional<BufferState> getBufferState() const;

    /// Rolling latency percentiles (transport/admission), if supported.
    virtual std::optional<LatencyStats> getLatencyStats() const;

    /// Overall controller health.
    ControllerStatus getStatus() const noexcept;

    /// Whether the transport currently considers the controller connected.
    bool hasConnection() const noexcept;

    /// Most recent warning/error event inside the configured hold window.
    std::optional<ControllerRecentEvent> getRecentEvent() const;

    /// Configure how long warning/error events affect status and UI presentation.
    void setRecentEventHoldTime(std::chrono::milliseconds holdTime) noexcept;
    std::chrono::milliseconds getRecentEventHoldTime() const noexcept;

    /// Aggregated controller errors since the last clear.
    std::vector<ControllerErrorInfo> getErrors() const;

    /// Clear aggregated error counters and intermittent warning state.
    void clearErrors();

    // arm status - needs to be set or no output!
    bool isArmed() const noexcept;
    void setArmed(bool state = true);

    /// Human-readable label for this controller (e.g. "Helios DAC 1").
    /// Set automatically by the framework after connectController().
    const std::string& getName() const noexcept;

    /// Stable unique identifier for this controller.
    /// Set automatically by the framework after connectController().
    const std::string& getID() const noexcept;

    // Offset expressed in 1/10,000th of a second (0.1 ms) units.
    void setScannerSync(double offsetTenThousandths); 
    double getScannerSync() const noexcept; 
    void setScannerSyncEnabled(bool enabled);
    bool isScannerSyncEnabled() const noexcept;
    void setVerbose(bool enabled);
    bool isVerbose() const noexcept;


protected:
    friend class ::libera::System;

    /// Worker loop implemented by subclasses.
    virtual void run() = 0;

    /**
     * @brief Ask the callback for more points and append them to the main buffer.
     *
     * Called from subclass run loops. Invokes the user-supplied callback and
     * stores the generated points in `pointsToSend` for the caller to encode
     * and submit.
     *
     * @param request Fill request (min points required, estimated render time).
     * @return false if no callback is installed, true if the callback path ran.
     */
    bool requestPoints(const PointFillRequest &request);

    /// Reset the startup blanking window to 1 ms worth of points.
    void resetStartupBlank();

    /// Consume the current startup blanking window against an already generated
    /// point batch. Useful when a transport detects a playback discontinuity
    /// after requestPoints() has already run.
    void applyStartupBlankToOutputPoints(std::vector<LaserPoint>& points);

    /// Reset the shutdown blanking window (blank-in-place before returning to centre).
    void resetShutdownBlank();

    /// Called by System::connectController() to stamp identity from ControllerInfo.
    void setControllerIdentity(std::string id, std::string name);

    template <typename... Args>
    void logInfoVerbose(Args&&... args) const {
        if (verbose.load(std::memory_order_relaxed)) {
            libera::log::logInfo(std::forward<Args>(args)...);
        }
    }

    double pointsToMillis(std::size_t pointCount) const;
    double pointsToMillis(std::size_t pointCount, std::uint32_t rate) const;
    int millisToPoints(double millis) const;
    int millisToPoints(float millis) const { return millisToPoints(static_cast<double>(millis)); }
    int millisToPoints(std::int64_t millis) const { return millisToPoints(static_cast<double>(millis)); }

    template <typename Rep, typename Period>
    int millisToPoints(const std::chrono::duration<Rep, Period>& duration) const {
        const auto millis = std::chrono::duration<double, std::milli>(duration).count();
        return millisToPoints(millis);
    }

    /// Add one latency sample to the rolling window used by getLatencyStats().
    void recordLatencySample(std::chrono::steady_clock::duration sample);

    /// Set host-estimated controller buffer capacity for default getBufferState().
    void setEstimatedBufferCapacity(int totalBufferPoints);

    /// Clear host-estimated buffer state; default getBufferState() returns nullopt.
    void clearEstimatedBufferState();

    /// Update the projected buffer snapshot used by default getBufferState().
    /// pointRateValue=0 uses getPointRate() at the time of this call.
    void updateEstimatedBufferSnapshot(
        int snapshotBufferFullness,
        std::chrono::steady_clock::time_point snapshotTime,
        std::uint32_t pointRateValue = 0);

    /// Convenience overload that stamps the snapshot at steady_clock::now().
    void updateEstimatedBufferSnapshotNow(
        int snapshotBufferFullness,
        std::uint32_t pointRateValue = 0);

    /// Apply the shared post-generation point processing pipeline.
    ///
    /// This keeps startup/shutdown blanking and scanner-sync behaviour
    /// identical whether the points came from the user callback or from an
    /// internal frame scheduler.
    void postProcessOutputPoints(std::vector<LaserPoint>& points);

    /// Temporarily skip colour-delay scanner sync in postProcessOutputPoints().
    /// Used by transports that send scanner-sync timing as protocol metadata
    /// for the receiver to apply at the hardware edge.
    void setScannerSyncPostProcessSuppressed(bool suppressed);
    bool isScannerSyncPostProcessSuppressed() const noexcept;

    /// Metrics from the most recent requestPoints() call on this controller.
    const PointRequestMetrics& lastPointRequestMetrics() const noexcept;

    /// Store requestPoints() diagnostics without changing the callback API.
    void recordPointRequestMetrics(const PointFillRequest& request,
                                   bool requestRan,
                                   std::size_t generatedPointCount,
                                   std::size_t finalPointCount);

    /// Estimate current buffer fullness by projecting consumption from an snapshot.
    /// If projection is not possible, fallbackBufferFullness is returned.
    int calculateBufferFullnessFromSnapshot(
        int snapshotBufferFullness,
        std::chrono::steady_clock::time_point snapshotTime,
        std::uint32_t rate,
        int fallbackBufferFullness,
        bool* projected = nullptr) const;

    static std::uint16_t encodeUnsigned16FromSignedUnit(float value);
    static std::uint16_t encodeUnsigned16FromUnit(float value);
    static std::uint16_t encodeUnsigned12FromSignedUnit(float value);
    static std::uint16_t encodeUnsigned12FromUnit(float value);
    static std::uint8_t encodeUnsigned8FromUnit(float value);

    static int clampBufferFullnessToCapacity(int pointsInBuffer,
                                             int totalBufferPoints);

    /// Shared helper for controllers that expose point-buffer fullness.
    static std::optional<BufferState> buildBufferState(int totalBufferPoints,
                                                          int pointsInBuffer);

    /// Update whether the controller connection is currently healthy.
    void setConnectionState(bool connected) noexcept;

    /// Increment a transient/intermittent error type counter.
    void recordIntermittentError(std::string_view errorType);

    // A controller that logs its own detailed failure can skip the generic
    // message while still updating the same error counters and status.
    enum class EventLog { Automatic, ControllerManaged };
    void recordConnectionError(std::string_view errorType, EventLog logging = EventLog::Automatic);

    std::string controllerName_;
    std::string controllerId_;

    std::atomic<bool> armed{false};

    std::thread worker;
    std::atomic<bool> running{false};
    std::atomic<bool> workerFinished{false};
    
    std::atomic<std::uint32_t> pointRate{30000};
    std::atomic<bool> verbose{false};

    /// The installed callback that generates points (may be empty if not set).
    RequestPointsCallback requestPointsCallback{};
    mutable std::mutex requestPointsCallbackMutex;

    /// Main buffer of points pending transmission to the controller.
    std::vector<LaserPoint> pointsToSend;
    PointRequestMetrics pointRequestMetrics{};
    // Stores 1/10,000th of a second units so we match legacy colour-shift semantics.
    std::atomic<double> scannerSyncTime{2.0}; // in 1/10,000 of a second
    std::atomic<bool> scannerSyncEnabled{true};
    std::atomic<bool> scannerSyncPostProcessSuppressed{false};
    // Arm/disarm can reset this delay line from the app thread while transport
    // workers are applying scanner sync, so every deque mutation is serialized.
    mutable std::mutex scannerSyncColourDelayLineMutex;
    std::deque<LaserPoint> scannerSyncColourDelayLine;
    std::atomic<int> startupBlankPointsRemaining{0};
    std::atomic<int> shutdownBlankPointsRemaining{0};
    float lastContentX{0.0f};
    float lastContentY{0.0f};

private:
    using SteadyRep = std::chrono::steady_clock::duration::rep;

    static constexpr std::size_t latencySampleWindow = 512;
    static constexpr std::int64_t defaultRecentEventHoldMillis = 4000;
    static constexpr std::int64_t repeatedEventLogIntervalMillis = 1000;
    mutable std::mutex latencySamplesMutex;
    std::deque<double> latencySamplesMs;
    mutable std::uint64_t latencyMutationCount{0};
    mutable std::uint64_t cachedLatencyMutationCount{std::numeric_limits<std::uint64_t>::max()};
    mutable LatencyStats cachedLatencyStats{};

    void recordRecentEvent(ControllerEventSeverity severity, std::string_view errorType,
                           EventLog logging = EventLog::Automatic);
    ControllerEventSeverity recentEventSeverityNow(std::chrono::steady_clock::time_point now) const noexcept;

    std::atomic<int> estimatedBufferCapacity{0};
    std::atomic<int> estimatedBufferSnapshotFullness{0};
    std::atomic<std::uint32_t> estimatedBufferSnapshotPointRate{0};
    std::atomic<SteadyRep> estimatedBufferSnapshotTick{0};
    std::atomic<bool> estimatedBufferSnapshotValid{false};

    std::atomic<bool> controllerConnected{false};
    std::atomic<SteadyRep> lastWarningTick{0};
    std::atomic<SteadyRep> lastErrorTick{0};
    std::atomic<std::int64_t> recentEventHoldMillis{defaultRecentEventHoldMillis};
    mutable std::mutex errorCountsMutex;
    std::unordered_map<std::string, std::uint64_t> errorCounts;
    std::unordered_map<std::string, SteadyRep> lastLoggedEventTicks;
    std::string lastWarningCode;
    std::string lastErrorCode;
};

} // namespace libera::core
