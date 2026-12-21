#pragma once
#include "libera/core/LaserController.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <map>
#include <iostream>
#include <string>
#include <thread>

namespace qa {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Point = libera::core::LaserPoint;
using Controller = libera::core::LaserController;

struct Options {
    std::string driver;
    unsigned rate, durationMs, seed;
    std::string fault;
};

struct Event {
    long long us;
    const char* kind;
    int64_t index, count, detail;
};

// Each producer owns its ring. Read only after the worker has stopped.
// Freeze shortly after a failure so long soaks retain its surrounding events.
struct Recorder {
    std::array<Event, 4096> events{};
    size_t written = 0, stopAt = SIZE_MAX;
    Clock::time_point origin = Clock::now();

    void note(const char* kind, int64_t index, int64_t count, int64_t detail = 0) {
        if (written >= stopAt) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - origin);
        events[written++ % events.size()] = {elapsed.count(), kind, index, count, detail};
    }
    void freeze() { stopAt = std::min(stopAt, written + 128); }
    void dump() const;
};

inline uint32_t mix(uint32_t value) {
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

// Reconstruct any expected point from its index without keeping the show in RAM.
// The colour and Y sequences do not wrap when the X ramp wraps.
inline Point signal(uint64_t index, unsigned seed) {
    const auto value = mix(uint32_t(index) ^ seed ^ uint32_t(index >> 32));
    Point p;
    p.x = float(index % 1024) / 512 - 1;
    p.y = float(value & 2047) / 1024 - 1;
    p.r = (index & 1) ? 1.f : .25f;
    p.g = float((value >> 12) & 255) / 255;
    p.b = float((value >> 20) & 255) / 255;
    p.i = float((value >> 28) & 15) / 15;
    p.u1 = p.g;
    p.u2 = p.b;
    if (index % 97 == 55) p.r = p.g = p.b = p.i = 0;
    return p;
}

struct Probe {
    explicit Probe(Options options) : opt(std::move(options)) {
        input.origin = wire.origin;
    }

    // The receiver publishes a small snapshot once per second. Disk writes
    // run on a separate thread so a slow filesystem cannot stall delivery.
    struct Progress {
        Clock::time_point next = Clock::now() + 1s;
        std::atomic<uint64_t> checked{0}, packets{0}, errors{0}, emptyUs{0}, longestEmptyUs{0}, longestGapUs{0};
    } progress;
    Options opt;
    Recorder input, wire;
    uint64_t blankFrom = 0;
    uint64_t generated = 0, position = 0, checked = 0, packets = 0;
    std::map<std::string, uint64_t> errorCounts;
    uint64_t lastErrorPacket = 0;
    uint64_t errors = 0, underflows = 0, overflows = 0, injected = 0, recovered = 0;
    std::atomic<bool> captureFailure{false};
    double emptyTotalMs = 0;
    double highWater = 0, maxGapMs = 0, maxStarvedMs = 0;
    Clock::time_point first{}, last{}, playUntil{};
    size_t firstCount = 0;
    uint64_t jitterEvents = 0;
    double maxJitterMs = 0;
    std::array<uint64_t, 2002> gaps{};
    uint64_t latencySamples = 0;
    double latencyP50 = 0, latencyP95 = 0, latencyP99 = 0, latencyMax = 0;

    // Seed by transfer index. The injected delay sequence is reproducible
    // even when scheduling and device readiness vary across platforms.
    void jitter() {
        if (opt.fault != "jitter") return;
        const unsigned delay = 50 + mix(opt.seed ^ unsigned(packets)) % 2501;
        wire.note("jitter_us", position, delay);
        if (!jitterEvents++) ++injected;
        maxJitterMs = std::max(maxJitterMs, delay / 1000.);
        std::this_thread::sleep_for(std::chrono::microseconds(delay));
    }

    double gapPercentile(double q) const {
        if (packets < 2) return 0;
        uint64_t total = 0;
        for (size_t i = 0; i < gaps.size(); ++i) {
            total += gaps[i];
            if (total >= (packets - 1) * q) return i / 10.;
        }
        return maxGapMs;
    }
    uint64_t driverErrorCount = 0;
    double maxCallbackMs = 0;
    double maxAudioWakeMs = 0, maxAudioRenderMs = 0;

    void configure(Controller& device) {
        device.setPointRate(opt.rate);
        device.setScannerSyncEnabled(false);
        device.setPointCallback([this](const auto& request, auto& output) {
            const auto begin = Clock::now();
            if (captureFailure.load(std::memory_order_relaxed)) input.freeze();
            input.note("request", generated, request.maximumPointsRequired, request.minimumPointsRequired);
            for (size_t i = 0; i < request.maximumPointsRequired; ++i)
                output.push_back(signal(generated++, opt.seed));
            maxCallbackMs = std::max(maxCallbackMs, std::chrono::duration<double, std::milli>(Clock::now() - begin).count());
        });
        device.setArmed(true);
    }

    Point expected() const {
        Point p = signal(position, opt.seed);
        if (position - blankFrom < (opt.rate + 500) / 1000) p.r = p.g = p.b = 0;
        return p;
    }

    void fail(const char* reason, int64_t observed = 0, int64_t wanted = 0) {
        ++errors;
        ++errorCounts[reason];
        lastErrorPacket = packets;
        wire.note(reason, position, observed, wanted);
        captureFailure.store(true, std::memory_order_relaxed);
        wire.freeze();
    }

    void check(int64_t observed, int64_t wanted, const char* field) {
        if (observed != wanted) fail(field, observed, wanted);
    }

    void advance() { ++position; ++checked; }

    bool trigger(const char* name) {
        if (opt.fault != name || injected || packets < 5 + mix(opt.seed) % 5) return false;
        ++injected;
        wire.note(name, position, packets);
        return true;
    }

    // Drain using elapsed receiver time, independently of the driver's estimate.
    // A new burst after a stall cannot erase a prior empty interval.
    void admit(size_t count, size_t capacity, unsigned rate, uint32_t checksum = 0, unsigned expectedRate = 0) {
        auto now = Clock::now();
        check(rate, expectedRate ? expectedRate : opt.rate, "rate");
        if (!rate) return;
        if (!packets) {
            first = playUntil = now;
            firstCount = count;
        } else {
            const auto gap = std::chrono::duration<double, std::milli>(now - last).count();
            ++gaps[std::min(gaps.size() - 1, size_t(std::ceil(gap * 10)))];
            maxGapMs = std::max(maxGapMs, gap);
            if (injected) ++recovered;
        }
        double left = std::chrono::duration<double>(playUntil - now).count();
        if (left < 0) {
            ++underflows;
            maxStarvedMs = std::max(maxStarvedMs, -left * 1000);
            emptyTotalMs -= left * 1000;
            if (opt.fault == "clean" && opt.driver != "ndi" && -left > .005) {
                captureFailure.store(true, std::memory_order_relaxed);
                wire.freeze();
            }
            wire.note("empty_us", position, int64_t(-left * 1e6));
            playUntil = now;
        }
        highWater = std::max(highWater, std::max(0.0, left) * rate + count);
        if (capacity && left * rate + count > capacity + 1) ++overflows;
        if (opt.fault == "drift" && !injected) {
            ++injected;
            wire.note("drift_ppm", position, 20000);
        }
        const auto speed = opt.fault == "drift" ? 1.02 : 1.;
        playUntil += std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(count / (rate * speed)));
        wire.note("packet", position, count, checksum);
        ++packets;
        last = now;
        if (opt.durationMs >= 10000 && now >= progress.next) {
            progress.checked.store(checked, std::memory_order_relaxed);
            progress.errors.store(errors, std::memory_order_relaxed);
            progress.emptyUs.store(uint64_t(emptyTotalMs * 1000), std::memory_order_relaxed);
            progress.longestEmptyUs.store(uint64_t(maxStarvedMs * 1000), std::memory_order_relaxed);
            progress.longestGapUs.store(uint64_t(maxGapMs * 1000), std::memory_order_relaxed);
            progress.packets.store(packets, std::memory_order_release);
            progress.next = now + 1s;
        }
    }

    void run(Controller& device) {
        configure(device);
        device.startThread();
        std::this_thread::sleep_for(std::chrono::milliseconds(opt.durationMs));
        device.stopThread();
        driverErrors(device);
    }

    void driverErrors(Controller& device) {
        if (const auto stats = device.getLatencyStats()) {
            latencySamples = stats->sampleCount;
            latencyP50 = stats->p50Ms;
            latencyP95 = stats->p95Ms;
            latencyP99 = stats->p99Ms;
            latencyMax = stats->maxMs;
        }
        for (const auto& error : device.getErrors()) {
            driverErrorCount += error.count;
            wire.note("driver_error", position, error.count);
            std::cout << "diagnostic " << error.code << ' ' << error.count << '\n';
            if (opt.fault == "clean") fail("driver");
        }
    }

    int report();
};

inline unsigned le16(const unsigned char* bytes) { return bytes[0] | (unsigned(bytes[1]) << 8); }
inline uint32_t digest(const unsigned char* bytes, size_t length) {
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < length; ++i) sum = (sum ^ bytes[i]) * 16777619u;
    return sum;
}

void usb(Probe&);
void audio(Probe&);
void ndi(Probe&);
void idn(Probe&);
void plugin(Probe&);
void network(Probe&);
} // namespace qa
