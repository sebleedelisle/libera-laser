#include "Probe.hpp"
#include "libera/log/Log.hpp"
#include <iostream>
#include <fstream>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace qa {
#ifdef _WIN32
// Match Liberation's process-local request. With the default Windows clock
// a nominal 1 ms receiver wait can consume an entire 10 ms output slot.
struct WindowsTimer {
    WindowsTimer() {
        if (timeBeginPeriod(1) != TIMERR_NOERROR)
            throw std::runtime_error("could not request Liberation's 1 ms timer");
    }
    ~WindowsTimer() { timeEndPeriod(1); }
};
#endif

// The app runner gives each long case a dedicated stream. No progress file
// is required for direct worker operation or short deterministic tests.
class ProgressWriter {
    std::ofstream file;
    std::mutex mutex;
    std::condition_variable changed;
    bool done = false;
    std::thread writer;
public:
    ProgressWriter(const Probe& test, const char* path) {
        if (!path) return;
        file.open(path);
        if (!file) throw std::runtime_error("could not create progress file");
        writer = std::thread([this, &test] {
            const auto& p = test.progress;
            std::unique_lock<std::mutex> lock(mutex);
            while (!changed.wait_for(lock, 5s, [this] { return done; })) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now() - test.wire.origin).count();
                file << elapsed << ' ' << p.packets.load(std::memory_order_acquire)
                     << ' ' << p.checked.load() << ' ' << p.errors.load() << ' ' << p.emptyUs.load()
                     << ' ' << p.longestEmptyUs.load() << ' ' << p.longestGapUs.load() << std::endl;
            }
        });
    }
    ~ProgressWriter() {
        if (!writer.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            done = true;
        }
        changed.notify_one();
        writer.join();
    }
};

void Recorder::dump() const {
    for (size_t i = written > events.size() ? written - events.size() : 0; i < written; ++i) {
        const auto& e = events[i % events.size()];
        std::cout << "event " << e.us << ' ' << e.kind << ' ' << e.index << ' '
                  << e.count << ' ' << e.detail << '\n';
    }
}

int Probe::report() {
    if (packets < 2 || checked == 0 || checked > generated) fail("missing_data");
    if (opt.fault != "clean" && (!injected || !recovered)) fail("no_recovery");
    const auto elapsed = std::chrono::duration<double>(last - first).count();
    const auto rate = elapsed > 0 ? (checked - firstCount) / elapsed : 0.;
    if (opt.fault == "disconnect" && driverErrorCount == 0) fail("missed_disconnect");
    // Video has no point FIFO. A full missed frame at 60 Hz is a visible drop.
    const bool late = opt.driver == "ndi" ? maxGapMs >= 2000.0 / 60 : maxStarvedMs > 5;
    if (opt.fault == "clean" && (late || overflows || elapsed < opt.durationMs * .0006))
        fail("timing");
    // A steady stream of tiny gaps can be worse than a single late packet.
    // Allow one initial scheduling interval on short runs.
    const auto emptyFraction = elapsed > 0 ? emptyTotalMs / (1000 * elapsed) : 0.;
    if (opt.fault == "clean" && emptyTotalMs > 10 && emptyFraction > .02 && opt.driver != "ndi")
        fail("sustained_underrun", int64_t(emptyFraction * 1000000), 20000);
    if (opt.fault == "stall" && maxStarvedMs < 10) fail("missed_stall");
    std::cout << "summary " << generated << ' ' << checked << ' ' << packets << ' ' << errors
              << ' ' << rate << ' ' << maxGapMs << ' ' << maxStarvedMs << ' ' << highWater
              << ' ' << underflows << ' ' << overflows << ' ' << injected << ' ' << recovered << ' ' << maxCallbackMs << ' ' << elapsed << '\n';
    std::cout << "metric empty_total_ms " << emptyTotalMs << '\n'
              << "metric empty_percent " << 100 * emptyFraction << '\n'
              << "metric drift_ppm " << (opt.fault == "drift" ? 20000 : 0) << '\n'
              << "metric gap_p50_ms " << gapPercentile(.5) << '\n'
              << "metric gap_p95_ms " << gapPercentile(.95) << '\n'
              << "metric gap_p99_ms " << gapPercentile(.99) << '\n'
              << "metric jitter_events " << jitterEvents << '\n'
              << "metric max_injected_ms " << maxJitterMs << '\n'
              << "metric latency_samples " << latencySamples << '\n';
    if (opt.driver == "avb")
        std::cout << "metric audio_wake_max_ms " << maxAudioWakeMs << '\n'
                  << "metric audio_render_max_ms " << maxAudioRenderMs << '\n';
    if (latencySamples)
        std::cout << "metric latency_p50_ms " << latencyP50 << '\n'
                  << "metric latency_p95_ms " << latencyP95 << '\n'
                  << "metric latency_p99_ms " << latencyP99 << '\n'
                  << "metric latency_max_ms " << latencyMax << '\n';
    for (const auto& error : errorCounts)
        std::cout << "metric error_" << error.first << ' ' << error.second << '\n';
    std::cout << "metric packets_since_error " << packets - lastErrorPacket << '\n';
    input.dump();
    wire.dump();
    return errors ? 1 : 0;
}

unsigned number(const char* value, unsigned low, unsigned high) {
    size_t end = 0;
    auto n = std::stoull(value, &end);
    if (value[end] || n < low || n > high) throw std::runtime_error("argument outside allowed range");
    return unsigned(n);
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 6 && argc != 7) throw std::runtime_error("usage: laser-test-worker DRIVER PPS MS SEED FAULT [PROGRESS]");
        qa::Options opt{argv[1], qa::number(argv[2], 10000, 60000), qa::number(argv[3], 250, 86400000),
                        qa::number(argv[4], 0, UINT32_MAX), argv[5]};
        // Bound verbose driver output independently of test duration.
        libera::log::setInfoLogHandler([](std::string_view line) {
            static std::atomic<size_t> lines{0};
            if (lines.fetch_add(1, std::memory_order_relaxed) < 128) std::cerr << line;
        });
#ifdef _WIN32
        qa::WindowsTimer timer;
#endif
        auto probe = std::make_unique<qa::Probe>(opt);
        qa::ProgressWriter progress(*probe, argc == 7 ? argv[6] : nullptr);
        if (opt.driver == "helios" || opt.driver == "lasercube-usb") qa::usb(*probe);
        else if (opt.driver == "avb") qa::audio(*probe);
        else if (opt.driver == "idn") qa::idn(*probe);
        else if (opt.driver == "plugin" || opt.driver == "plugin-frame") qa::plugin(*probe);
#ifdef LIBERA_QA_NDI
        else if (opt.driver == "ndi") qa::ndi(*probe);
#endif
        else qa::network(*probe);
        return probe->report();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
