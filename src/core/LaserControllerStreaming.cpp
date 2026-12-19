#include "libera/core/LaserControllerStreaming.hpp"
#include "libera/core/BufferEstimator.hpp"
#include "libera/core/ControllerErrorTypes.hpp"
#include "libera/log/Log.hpp"
#include <cassert>
#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <cstring>

#if defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#endif

#if defined(__linux__)
#include <sched.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX // Keep Windows headers from defining min/max macros that break std::min/std::max.
#endif
#include <windows.h>
#endif

namespace libera::core {
namespace {

#if defined(_WIN32)
class WindowsMmcssThreadRegistration {
public:
    WindowsMmcssThreadRegistration() {
        if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST)) {
            logInfo("[LaserControllerStreaming] SetThreadPriority failed", static_cast<int>(GetLastError()));
        }

        avrtModule = LoadLibraryW(L"avrt.dll");
        if (!avrtModule) {
            logInfo("[LaserControllerStreaming] LoadLibraryW(avrt.dll) failed",
                    static_cast<int>(GetLastError()));
            return;
        }

        setCharacteristics = reinterpret_cast<AvSetMmThreadCharacteristicsWFn>(
            GetProcAddress(avrtModule, "AvSetMmThreadCharacteristicsW"));
        setPriority = reinterpret_cast<AvSetMmThreadPriorityFn>(
            GetProcAddress(avrtModule, "AvSetMmThreadPriority"));
        revertCharacteristics = reinterpret_cast<AvRevertMmThreadCharacteristicsFn>(
            GetProcAddress(avrtModule, "AvRevertMmThreadCharacteristics"));

        if (!setCharacteristics || !setPriority || !revertCharacteristics) {
            logInfo("[LaserControllerStreaming] avrt.dll MMCSS entry point lookup failed");
            FreeLibrary(avrtModule);
            avrtModule = nullptr;
            return;
        }

        DWORD taskIndex = 0;
        mmcssHandle = setCharacteristics(L"Pro Audio", &taskIndex);
        if (!mmcssHandle) {
            logInfo("[LaserControllerStreaming] AvSetMmThreadCharacteristicsW failed",
                    static_cast<int>(GetLastError()));
            return;
        }

        constexpr int avrtPriorityCritical = 2;
        if (!setPriority(mmcssHandle, avrtPriorityCritical)) {
            logInfo("[LaserControllerStreaming] AvSetMmThreadPriority failed",
                    static_cast<int>(GetLastError()));
        }
    }

    ~WindowsMmcssThreadRegistration() {
        if (mmcssHandle && revertCharacteristics) {
            if (!revertCharacteristics(mmcssHandle)) {
                logInfo("[LaserControllerStreaming] AvRevertMmThreadCharacteristics failed",
                        static_cast<int>(GetLastError()));
            }
        }
        if (avrtModule) {
            FreeLibrary(avrtModule);
        }
    }

    WindowsMmcssThreadRegistration(const WindowsMmcssThreadRegistration&) = delete;
    WindowsMmcssThreadRegistration& operator=(const WindowsMmcssThreadRegistration&) = delete;

private:
    using AvSetMmThreadCharacteristicsWFn = HANDLE (WINAPI *)(LPCWSTR, LPDWORD);
    using AvSetMmThreadPriorityFn = BOOL (WINAPI *)(HANDLE, int);
    using AvRevertMmThreadCharacteristicsFn = BOOL (WINAPI *)(HANDLE);

    HMODULE avrtModule = nullptr;
    HANDLE mmcssHandle = nullptr;
    AvSetMmThreadPriorityFn setPriority = nullptr;
    AvRevertMmThreadCharacteristicsFn revertCharacteristics = nullptr;
    AvSetMmThreadCharacteristicsWFn setCharacteristics = nullptr;
};
#endif

void elevateWorkerThreadPriority() {
#if defined(__APPLE__)
    // macOS: keep streaming responsive without competing with UI/input/render
    // work at the top interactive QoS class.
    const int rc = pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    if (rc != 0) {
        logInfo("[LaserControllerStreaming] pthread_set_qos_class_self_np failed", rc);
    }
#elif defined(__linux__)
    // Linux: try realtime scheduling; may require CAP_SYS_NICE or root.
    sched_param sch{};
    sch.sched_priority = 10; // modest priority within FIFO range
    const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sch);
    if (rc != 0) {
        logInfo("[LaserControllerStreaming] pthread_setschedparam failed", rc, std::strerror(rc));
    }
#elif defined(_WIN32)
    // Windows: boost thread priority within the process.
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST)) {
        logInfo("[LaserControllerStreaming] SetThreadPriority failed", static_cast<int>(GetLastError()));
    }
#endif
}

class WorkerThreadPriorityScope {
public:
    WorkerThreadPriorityScope() {
#if !defined(_WIN32)
        elevateWorkerThreadPriority();
#endif
    }

private:
#if defined(_WIN32)
    WindowsMmcssThreadRegistration mmcssRegistration;
#endif
};

double percentileFromSortedSamples(const std::vector<double>& sorted, double percentile) {
    if (sorted.empty()) {
        return 0.0;
    }

    const double clampedPercentile = std::clamp(percentile, 0.0, 1.0);
    const double rawIndex = clampedPercentile * static_cast<double>(sorted.size() - 1);
    const auto lower = static_cast<std::size_t>(std::floor(rawIndex));
    const auto upper = static_cast<std::size_t>(std::ceil(rawIndex));
    if (lower == upper) {
        return sorted[lower];
    }

    const double weight = rawIndex - static_cast<double>(lower);
    return sorted[lower] + ((sorted[upper] - sorted[lower]) * weight);
}

const char* controllerEventSeverityLabel(ControllerEventSeverity severity) {
    switch (severity) {
        case ControllerEventSeverity::Warning:
            return "warning";
        case ControllerEventSeverity::Error:
            return "error";
        case ControllerEventSeverity::None:
            break;
    }

    return "none";
}
} // namespace

LaserControllerStreaming::LaserControllerStreaming() {
    pointsToSend.reserve(30000);
}

LaserControllerStreaming::~LaserControllerStreaming() {
    stopThread();
}

void LaserControllerStreaming::setRequestPointsCallback(const RequestPointsCallback &callback) {
    std::lock_guard<std::mutex> lock(requestPointsCallbackMutex);
    // Callback swaps can race the worker thread, so copy under a mutex and let
    // requestPoints() work with a stable local copy for the rest of the call.
    requestPointsCallback = callback;
}

bool LaserControllerStreaming::requestPoints(const PointFillRequest &request) {
    RequestPointsCallback callback;
    {
        std::lock_guard<std::mutex> lock(requestPointsCallbackMutex);
        callback = requestPointsCallback;
    }

    if (!callback) {
        // No callback set, so there is no way to produce points.
        recordPointRequestMetrics(request, false, 0, 0);
        return false;
    }

    // Reset transmission buffer while retaining capacity.
    pointsToSend.clear();

    // Ask the user-supplied callback to append new points.
    callback(request, pointsToSend);
    const auto generatedPointCount = pointsToSend.size();

    // Debug-only: enforce the contract that the callback produced at least the requested minimum.
    assert(pointsToSend.size() >= request.minimumPointsRequired &&
           "Callback did not provide the minimum required number of points.");
  
    assert(pointsToSend.size() <= request.maximumPointsRequired &&
               "Callback produced more points than allowed by maximumPointsRequired.");
    if(pointsToSend.size()>request.maximumPointsRequired) {
        logInfo("[LaserControllerStreaming::requestPoints] clamped oversized point request",
                "maximum", request.maximumPointsRequired,
                "actual", pointsToSend.size());
        pointsToSend.resize(request.maximumPointsRequired); 

    } else if(pointsToSend.size()<request.minimumPointsRequired) {
        // fill up the buffer with blanks
        const std::size_t missing = request.minimumPointsRequired - pointsToSend.size();
        const LaserPoint blankPoint{};
        pointsToSend.insert(pointsToSend.end(), missing, blankPoint);
    }

    sanitizeLaserPoints(pointsToSend);
    postProcessOutputPoints(pointsToSend);
    recordPointRequestMetrics(request, true, generatedPointCount, pointsToSend.size());

    return true;
}

void LaserControllerStreaming::applyStartupBlankToOutputPoints(std::vector<LaserPoint>& points) {
    int blankPointsRemaining = startupBlankPointsRemaining.load(std::memory_order_relaxed);
    if (blankPointsRemaining > 0) {
        for (auto &point : points) {
            if (blankPointsRemaining <= 0) {
                break;
            }
            point.r = 0.0f;
            point.g = 0.0f;
            point.b = 0.0f;
            --blankPointsRemaining;
        }
        startupBlankPointsRemaining.store(blankPointsRemaining, std::memory_order_relaxed);
    }
}

void LaserControllerStreaming::postProcessOutputPoints(std::vector<LaserPoint>& points) {
    // Apply startup blanking (first N points forced to black).
    // X/Y pass through so galvos can travel to content position while dark.
    // The delay line was cleared in resetStartupBlank() so it fills with
    // blank-RGB points, providing additional natural blanking during transition.
    applyStartupBlankToOutputPoints(points);

    if(!armed.load(std::memory_order_relaxed)) {
        // Shutdown blanking: hold at last content position (dark) long enough
        // to flush the scanner sync colour delay line, then move to centre.
        int shutdownRemaining = shutdownBlankPointsRemaining.load(std::memory_order_relaxed);
        for (auto &point : points) {
            point.r = 0.0f;
            point.g = 0.0f;
            point.b = 0.0f;
            if (shutdownRemaining > 0) {
                point.x = lastContentX;
                point.y = lastContentY;
                --shutdownRemaining;
            } else {
                point.x = 0.0f;
                point.y = 0.0f;
            }
        }
        shutdownBlankPointsRemaining.store(std::max(shutdownRemaining, 0), std::memory_order_relaxed);
    } else {
        // Track last content position for use during shutdown blanking.
        if (!points.empty()) {
            const auto& lastPoint = points.back();
            lastContentX = lastPoint.x;
            lastContentY = lastPoint.y;
        }
    } 

    if (scannerSyncPostProcessSuppressed.load(std::memory_order_relaxed) ||
        !scannerSyncEnabled.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> delayLineLock(scannerSyncColourDelayLineMutex);
        scannerSyncColourDelayLine.clear();
        return;
    }

    // Applies scanner sync.
    const double syncTenThousandths =
        std::max(scannerSyncTime.load(std::memory_order_relaxed), 0.0);
    
    const auto shiftPointCount =
        static_cast<std::size_t>(millisToPoints(syncTenThousandths * 0.1));

    std::lock_guard<std::mutex> delayLineLock(scannerSyncColourDelayLineMutex);
    scannerSyncColourDelayLine.resize(shiftPointCount); 

    if(shiftPointCount>0) { 
        // Feed the FIFO with geometry points while reusing the delayed colour sample
        // from `scannerSyncColourDelayLine`. This keeps X/Y data contiguous but shifts
        // RGB by the requested number of points so colour modulation stays aligned
        // with the mirrors even when their propagation times differ.
        for (auto &point : points) {
            scannerSyncColourDelayLine.push_back(point);
            const LaserPoint colourPoint = scannerSyncColourDelayLine.front();
            scannerSyncColourDelayLine.pop_front();
            point.r = colourPoint.r;
            point.g = colourPoint.g;
            point.b = colourPoint.b;
        }
    }
}

const PointRequestMetrics& LaserControllerStreaming::lastPointRequestMetrics() const noexcept {
    return pointRequestMetrics;
}

void LaserControllerStreaming::recordPointRequestMetrics(const PointFillRequest& request,
                                                         bool requestRan,
                                                         std::size_t generatedPointCount,
                                                         std::size_t finalPointCount) {
    PointRequestMetrics metrics;
    metrics.requestRan = requestRan;
    metrics.requestedMinimum = request.minimumPointsRequired;
    metrics.requestedMaximum = request.maximumPointsRequired;
    metrics.generatedPointCount = generatedPointCount;
    metrics.finalPointCount = finalPointCount;

    if (requestRan) {
        if (generatedPointCount < request.minimumPointsRequired) {
            metrics.blankPaddingPointCount =
                request.minimumPointsRequired - generatedPointCount;
        }
        if (generatedPointCount > request.maximumPointsRequired) {
            metrics.clampedPointCount =
                generatedPointCount - request.maximumPointsRequired;
        }
    }

    pointRequestMetrics = metrics;
}


void LaserControllerStreaming::startThread() {
    if (running) return; // Already running.
    workerFinished.store(false, std::memory_order_relaxed);
    running = true;
    worker = std::thread([this] {
        try {
            WorkerThreadPriorityScope workerThreadPriorityScope;
            this->run();
        } catch (const std::exception& e) {
            logError("[LaserControllerStreaming] uncaught exception in worker thread", e.what());
            running.store(false);
            recordConnectionError(error_types::network::connectionLost);
        } catch (...) {
            logError("[LaserControllerStreaming] uncaught unknown exception in worker thread");
            running.store(false);
            recordConnectionError(error_types::network::connectionLost);
        }
        workerFinished.store(true, std::memory_order_release);
    });
}

void LaserControllerStreaming::stopThread() {
    logInfoVerbose("[LaserControllerStreaming] stopThread()");
    running = false;
    timedJoin(worker, workerFinished, std::chrono::milliseconds(5000),
              "LaserControllerStreaming::worker");
}

double LaserControllerStreaming::pointsToMillis(std::size_t pointCount) const {
    return pointsToMillis(pointCount, getPointRate());
}

double LaserControllerStreaming::pointsToMillis(std::size_t pointCount, std::uint32_t rate) const {
    if (rate == 0 || pointCount == 0) {
        return 0.0;
    }

    const double millis =
        (static_cast<double>(pointCount) * 1000.0) / static_cast<double>(rate);

    return std::max(millis, 0.0);
}

int LaserControllerStreaming::millisToPoints(double millis) const {
    const auto rate = getPointRate();
    if (rate == 0 || millis <= 0.0) {
        return 0;
    }

    const double seconds = millis / 1000.0;
    const double rawPoints = seconds * static_cast<double>(rate);
    const auto rounded = static_cast<long long>(std::llround(rawPoints));

    if (rounded <= 0) {
        return 0;
    }

    return static_cast<int>(std::min<long long>(rounded, std::numeric_limits<int>::max()));
}

bool LaserControllerStreaming::isArmed() const noexcept {
    return armed.load(std::memory_order_relaxed);
}

const std::string& LaserControllerStreaming::getName() const noexcept {
    return controllerName_;
}

const std::string& LaserControllerStreaming::getID() const noexcept {
    return controllerId_;
}

void LaserControllerStreaming::setControllerIdentity(std::string id, std::string name) {
    controllerId_ = std::move(id);
    controllerName_ = std::move(name);
}

void LaserControllerStreaming::setArmed(bool state) {
    const bool wasArmed = armed.exchange(state, std::memory_order_relaxed);
    if (state && !wasArmed) {
        resetStartupBlank();
    }
    if (!state && wasArmed) {
        resetShutdownBlank();
    }
} 

void LaserControllerStreaming::setPointRate(std::uint32_t pointRateValue) {
    pointRate.store(pointRateValue, std::memory_order_relaxed);
}

std::uint32_t LaserControllerStreaming::getPointRate() const noexcept {
    return pointRate.load(std::memory_order_relaxed);
}

std::optional<BufferState> LaserControllerStreaming::getBufferState() const {
    const int totalBufferPoints =
        estimatedBufferCapacity.load(std::memory_order_relaxed);
    if (totalBufferPoints <= 0) {
        return std::nullopt;
    }

    if (!estimatedBufferSnapshotValid.load(std::memory_order_relaxed)) {
        return buildBufferState(totalBufferPoints, 0);
    }

    const int snapshotBufferFullness =
        estimatedBufferSnapshotFullness.load(std::memory_order_relaxed);
    auto snapshotPointRate =
        estimatedBufferSnapshotPointRate.load(std::memory_order_relaxed);
    if (snapshotPointRate == 0) {
        snapshotPointRate = getPointRate();
    }

    const auto snapshotTick = estimatedBufferSnapshotTick.load(std::memory_order_relaxed);
    const auto snapshotTime = std::chrono::steady_clock::time_point{
        std::chrono::steady_clock::duration{snapshotTick}};

    const int estimatedBufferFullness = calculateBufferFullnessFromSnapshot(
        snapshotBufferFullness,
        snapshotTime,
        snapshotPointRate,
        snapshotBufferFullness);

    return buildBufferState(totalBufferPoints, estimatedBufferFullness);
}

std::optional<LatencyStats> LaserControllerStreaming::getLatencyStats() const {
    std::lock_guard<std::mutex> lock(latencySamplesMutex);
    if (latencySamplesMs.empty()) {
        return std::nullopt;
    }

    // Return cached result if the sample set hasn't changed since last computation.
    if (latencyMutationCount == cachedLatencyMutationCount) {
        return cachedLatencyStats;
    }

    std::vector<double> sortedSamples(latencySamplesMs.begin(), latencySamplesMs.end());
    std::sort(sortedSamples.begin(), sortedSamples.end());

    LatencyStats stats;
    stats.sampleCount = sortedSamples.size();
    stats.p50Ms = percentileFromSortedSamples(sortedSamples, 0.50);
    stats.p95Ms = percentileFromSortedSamples(sortedSamples, 0.95);
    stats.p99Ms = percentileFromSortedSamples(sortedSamples, 0.99);
    stats.maxMs = sortedSamples.back();

    cachedLatencyStats = stats;
    cachedLatencyMutationCount = latencyMutationCount;
    return stats;
}

ControllerStatus LaserControllerStreaming::getStatus() const noexcept {
    if (!controllerConnected.load(std::memory_order_relaxed)) {
        return ControllerStatus::Error;
    }

    switch (recentEventSeverityNow(std::chrono::steady_clock::now())) {
        case ControllerEventSeverity::Error:
            return ControllerStatus::Error;
        case ControllerEventSeverity::Warning:
            return ControllerStatus::Issues;
        case ControllerEventSeverity::None:
            break;
    }

    return ControllerStatus::Good;
}

bool LaserControllerStreaming::hasConnection() const noexcept {
    return controllerConnected.load(std::memory_order_relaxed);
}

std::optional<ControllerRecentEvent> LaserControllerStreaming::getRecentEvent() const {
    const auto now = std::chrono::steady_clock::now();
    const ControllerEventSeverity severity = recentEventSeverityNow(now);
    if (severity == ControllerEventSeverity::None) {
        return std::nullopt;
    }

    const SteadyRep eventTick =
        severity == ControllerEventSeverity::Error
            ? lastErrorTick.load(std::memory_order_relaxed)
            : lastWarningTick.load(std::memory_order_relaxed);
    const auto eventTime = std::chrono::steady_clock::time_point{
        std::chrono::steady_clock::duration{eventTick}};
    auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - eventTime);
    if (age < std::chrono::milliseconds{0}) {
        age = std::chrono::milliseconds{0};
    }

    std::string code;
    {
        std::lock_guard<std::mutex> lock(errorCountsMutex);
        code = severity == ControllerEventSeverity::Error ? lastErrorCode : lastWarningCode;
    }

    ControllerRecentEvent event;
    event.severity = severity;
    event.code = code;
    event.label = std::string(error_types::labelFor(code));
    event.age = age;
    event.holdTime = getRecentEventHoldTime();
    return event;
}

void LaserControllerStreaming::setRecentEventHoldTime(std::chrono::milliseconds holdTime) noexcept {
    const auto clamped = std::max<std::int64_t>(0, holdTime.count());
    recentEventHoldMillis.store(clamped, std::memory_order_relaxed);
}

std::chrono::milliseconds LaserControllerStreaming::getRecentEventHoldTime() const noexcept {
    return std::chrono::milliseconds{
        std::max<std::int64_t>(0, recentEventHoldMillis.load(std::memory_order_relaxed))};
}

std::vector<ControllerErrorInfo> LaserControllerStreaming::getErrors() const {
    std::vector<ControllerErrorInfo> snapshot;
    {
        std::lock_guard<std::mutex> lock(errorCountsMutex);
        snapshot.reserve(errorCounts.size());
        for (const auto& entry : errorCounts) {
            snapshot.push_back(ControllerErrorInfo{
                entry.first,
                std::string(error_types::labelFor(entry.first)),
                entry.second});
        }
    }

    std::sort(snapshot.begin(), snapshot.end(),
              [](const ControllerErrorInfo& a, const ControllerErrorInfo& b) {
                  if (a.count != b.count) {
                      return a.count > b.count;
                  }
                  return a.code < b.code;
              });
    return snapshot;
}

void LaserControllerStreaming::clearErrors() {
    lastWarningTick.store(0, std::memory_order_relaxed);
    lastErrorTick.store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(errorCountsMutex);
    errorCounts.clear();
    lastLoggedEventTicks.clear();
    lastWarningCode.clear();
    lastErrorCode.clear();
}

void LaserControllerStreaming::recordLatencySample(std::chrono::steady_clock::duration sample) {
    const double sampleMs =
        std::chrono::duration<double, std::milli>(sample).count();
    if (sampleMs < 0.0 || !std::isfinite(sampleMs)) {
        return;
    }

    std::lock_guard<std::mutex> lock(latencySamplesMutex);
    latencySamplesMs.push_back(sampleMs);
    ++latencyMutationCount;
    while (latencySamplesMs.size() > latencySampleWindow) {
        latencySamplesMs.pop_front();
    }
}

void LaserControllerStreaming::setEstimatedBufferCapacity(int totalBufferPoints) {
    estimatedBufferCapacity.store(std::max(0, totalBufferPoints), std::memory_order_relaxed);
}

void LaserControllerStreaming::clearEstimatedBufferState() {
    estimatedBufferSnapshotValid.store(false, std::memory_order_relaxed);
    estimatedBufferCapacity.store(0, std::memory_order_relaxed);
    estimatedBufferSnapshotFullness.store(0, std::memory_order_relaxed);
    estimatedBufferSnapshotPointRate.store(0, std::memory_order_relaxed);
    estimatedBufferSnapshotTick.store(0, std::memory_order_relaxed);
}

void LaserControllerStreaming::updateEstimatedBufferSnapshot(
    int snapshotBufferFullness,
    std::chrono::steady_clock::time_point snapshotTime,
    std::uint32_t pointRateValue) {
    estimatedBufferSnapshotFullness.store(std::max(0, snapshotBufferFullness), std::memory_order_relaxed);
    if (pointRateValue == 0) {
        pointRateValue = getPointRate();
    }
    estimatedBufferSnapshotPointRate.store(pointRateValue, std::memory_order_relaxed);
    estimatedBufferSnapshotTick.store(snapshotTime.time_since_epoch().count(), std::memory_order_relaxed);
    estimatedBufferSnapshotValid.store(true, std::memory_order_relaxed);
}

void LaserControllerStreaming::updateEstimatedBufferSnapshotNow(
    int snapshotBufferFullness,
    std::uint32_t pointRateValue) {
    updateEstimatedBufferSnapshot(
        snapshotBufferFullness,
        std::chrono::steady_clock::now(),
        pointRateValue);
}

int LaserControllerStreaming::calculateBufferFullnessFromSnapshot(
    int snapshotBufferFullness,
    std::chrono::steady_clock::time_point snapshotTime,
    std::uint32_t rate,
    int fallbackBufferFullness,
    bool* projected) const {
    const auto estimate = BufferEstimator::estimateFromSnapshot(
        snapshotBufferFullness,
        snapshotTime,
        rate);

    if (projected) {
        *projected = estimate.projected;
    }

    if (!estimate.projected) {
        return std::max(0, fallbackBufferFullness);
    }
    return std::max(0, estimate.bufferFullness);
}

std::uint16_t LaserControllerStreaming::encodeUnsigned16FromSignedUnit(float value) {
    const float clamped = sanitizeSignedUnitValue(value);
    const float normalized = (clamped * 0.5f) + 0.5f;
    return static_cast<std::uint16_t>(std::lround(normalized * 65535.0f));
}

std::uint16_t LaserControllerStreaming::encodeUnsigned16FromUnit(float value) {
    const float clamped = sanitizeUnitValue(value);
    return static_cast<std::uint16_t>(std::lround(clamped * 65535.0f));
}

std::uint16_t LaserControllerStreaming::encodeUnsigned12FromSignedUnit(float value) {
    const float clamped = sanitizeSignedUnitValue(value);
    const float normalized = (clamped * 0.5f) + 0.5f;
    return static_cast<std::uint16_t>(std::lround(normalized * 4095.0f));
}

std::uint16_t LaserControllerStreaming::encodeUnsigned12FromUnit(float value) {
    const float clamped = sanitizeUnitValue(value);
    return static_cast<std::uint16_t>(std::lround(clamped * 4095.0f));
}

std::uint8_t LaserControllerStreaming::encodeUnsigned8FromUnit(float value) {
    const float clamped = sanitizeUnitValue(value);
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
}

int LaserControllerStreaming::clampBufferFullnessToCapacity(
    int pointsInBuffer,
    int totalBufferPoints) {
    if (totalBufferPoints <= 0) {
        return 0;
    }
    return std::clamp(pointsInBuffer, 0, totalBufferPoints);
}

std::optional<BufferState> LaserControllerStreaming::buildBufferState(
    int totalBufferPoints,
    int pointsInBuffer) {
    if (totalBufferPoints <= 0) {
        return std::nullopt;
    }

    BufferState state;
    state.totalBufferPoints = totalBufferPoints;
    state.pointsInBuffer = clampBufferFullnessToCapacity(pointsInBuffer, totalBufferPoints);
    return state;
}

void LaserControllerStreaming::setConnectionState(bool connected) noexcept {
    controllerConnected.store(connected, std::memory_order_relaxed);
}

void LaserControllerStreaming::recordIntermittentError(std::string_view errorType) {
    recordRecentEvent(ControllerEventSeverity::Warning, errorType);
}

void LaserControllerStreaming::recordConnectionError(std::string_view errorType, EventLog logging) {
    recordRecentEvent(ControllerEventSeverity::Error, errorType, logging);
    setConnectionState(false);
}

void LaserControllerStreaming::recordRecentEvent(ControllerEventSeverity severity,
                                                 std::string_view errorType,
                                                 EventLog logging) {
    if (errorType.empty() || severity == ControllerEventSeverity::None) {
        return;
    }

    const std::string code(errorType);
    const auto now = std::chrono::steady_clock::now();
    const SteadyRep nowTick = now.time_since_epoch().count();
    std::uint64_t count = 0;
    bool shouldLog = false;
    {
        std::lock_guard<std::mutex> lock(errorCountsMutex);
        count = ++errorCounts[code];
        if (severity == ControllerEventSeverity::Error) {
            lastErrorCode = code;
        } else {
            lastWarningCode = code;
        }

        const auto [it, inserted] = lastLoggedEventTicks.try_emplace(code, SteadyRep{0});
        const auto lastLogTime = std::chrono::steady_clock::time_point{
            std::chrono::steady_clock::duration{it->second}};
        const bool logIntervalElapsed =
            it->second == 0 ||
            (now - lastLogTime) >= std::chrono::milliseconds{repeatedEventLogIntervalMillis};
        shouldLog = inserted || count == 1 || logIntervalElapsed;
        if (shouldLog) {
            it->second = nowTick;
        }
    }

    if (severity == ControllerEventSeverity::Error) {
        lastErrorTick.store(nowTick, std::memory_order_relaxed);
    } else {
        lastWarningTick.store(nowTick, std::memory_order_relaxed);
    }

    if (!shouldLog || logging == EventLog::ControllerManaged) {
        return;
    }

    const char* severityLabel = controllerEventSeverityLabel(severity);
    const std::string_view eventLabel = error_types::labelFor(code);
    if (severity == ControllerEventSeverity::Error) {
        logError("[LaserControllerStreaming] controller event",
                 severityLabel,
                 code,
                 eventLabel,
                 "count",
                 count);
    } else {
        logInfo("[LaserControllerStreaming] controller event",
                severityLabel,
                code,
                eventLabel,
                "count",
                count);
    }
}

ControllerEventSeverity LaserControllerStreaming::recentEventSeverityNow(
    std::chrono::steady_clock::time_point now) const noexcept {
    const auto holdTime = getRecentEventHoldTime();
    if (holdTime <= std::chrono::milliseconds{0}) {
        return ControllerEventSeverity::None;
    }

    const SteadyRep warningTick = lastWarningTick.load(std::memory_order_relaxed);
    const SteadyRep errorTick = lastErrorTick.load(std::memory_order_relaxed);
    if (warningTick == 0 && errorTick == 0) {
        return ControllerEventSeverity::None;
    }

    const SteadyRep latestTick = std::max(warningTick, errorTick);
    const auto eventTime = std::chrono::steady_clock::time_point{
        std::chrono::steady_clock::duration{latestTick}};
    const auto eventAge = now - eventTime;
    if (eventAge < std::chrono::steady_clock::duration{0} ||
        eventAge > holdTime) {
        return ControllerEventSeverity::None;
    }

    return latestTick == errorTick ? ControllerEventSeverity::Error
                                   : ControllerEventSeverity::Warning;
}

void LaserControllerStreaming::resetStartupBlank() {
    const int blankPoints = millisToPoints(1.0f);
    startupBlankPointsRemaining.store(blankPoints, std::memory_order_relaxed);
    std::lock_guard<std::mutex> delayLineLock(scannerSyncColourDelayLineMutex);
    scannerSyncColourDelayLine.clear();
}

void LaserControllerStreaming::resetShutdownBlank() {
    // Hold at last content position (dark) long enough to flush the scanner
    // sync colour delay line plus 1 ms dwell, so no stale colours leak through
    // as galvos travel back to centre.
    const double syncTenThousandths =
        scannerSyncEnabled.load(std::memory_order_relaxed)
            ? std::max(scannerSyncTime.load(std::memory_order_relaxed), 0.0)
            : 0.0;
    const int syncPoints = static_cast<int>(millisToPoints(syncTenThousandths * 0.1));
    const int dwellPoints = millisToPoints(1.0);
    shutdownBlankPointsRemaining.store(syncPoints + dwellPoints, std::memory_order_relaxed);
    std::lock_guard<std::mutex> delayLineLock(scannerSyncColourDelayLineMutex);
    scannerSyncColourDelayLine.clear();
}

void LaserControllerStreaming::setVerbose(bool enabled) {
    verbose.store(enabled, std::memory_order_relaxed);
}

bool LaserControllerStreaming::isVerbose() const noexcept {
    return verbose.load(std::memory_order_relaxed);
}

void LaserControllerStreaming::setScannerSync(double offsetTenThousandths) {
    const double clamped = std::max(offsetTenThousandths, 0.0);
    scannerSyncTime.store(clamped, std::memory_order_relaxed);
}

double LaserControllerStreaming::getScannerSync() const noexcept {
    return scannerSyncTime.load(std::memory_order_relaxed);
}

void LaserControllerStreaming::setScannerSyncEnabled(bool enabled) {
    const bool wasEnabled = scannerSyncEnabled.exchange(enabled, std::memory_order_relaxed);
    if (wasEnabled != enabled) {
        std::lock_guard<std::mutex> delayLineLock(scannerSyncColourDelayLineMutex);
        scannerSyncColourDelayLine.clear();
    }
}

bool LaserControllerStreaming::isScannerSyncEnabled() const noexcept {
    return scannerSyncEnabled.load(std::memory_order_relaxed);
}

void LaserControllerStreaming::setScannerSyncPostProcessSuppressed(bool suppressed) {
    const bool wasSuppressed =
        scannerSyncPostProcessSuppressed.exchange(suppressed, std::memory_order_relaxed);
    if (wasSuppressed != suppressed) {
        std::lock_guard<std::mutex> delayLineLock(scannerSyncColourDelayLineMutex);
        scannerSyncColourDelayLine.clear();
    }
}

bool LaserControllerStreaming::isScannerSyncPostProcessSuppressed() const noexcept {
    return scannerSyncPostProcessSuppressed.load(std::memory_order_relaxed);
}

} // namespace libera::core
