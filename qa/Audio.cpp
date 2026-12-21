#include "Probe.hpp"
#include "avb/AvbDeviceRuntime.hpp"
#include <stdexcept>
#if defined(__APPLE__)
#include <pthread.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace qa {
namespace {
using namespace libera::avb::detail;

struct Stream final : AudioOutputStream {
    unsigned rate;
    bool start() override { return true; }
    void stop() override {}
    uint32_t pointRate() const override { return rate; }
    uint32_t channelCount() const override { return 16; }
};

struct Host final : AudioHost {
    AudioOutputCallback render;
    std::vector<AudioOutputDeviceInfo> listOutputDevices() override { return {}; }
    std::unique_ptr<AudioOutputStream> openOutputStream(const AudioOutputDeviceInfo&,
                                                       uint32_t rate, AudioOutputCallback cb) override {
        render = std::move(cb);
        auto stream = std::make_unique<Stream>();
        stream->rate = rate;
        return stream;
    }
};
}

void audio(Probe& test) {
    auto host = std::make_shared<Host>();
    AudioOutputDeviceInfo info{1, "qa", "qa", 16, test.opt.rate, false, {test.opt.rate}};
    auto runtime = std::make_shared<AvbDeviceRuntime>(host, info);
    auto device = std::make_shared<libera::avb::AvbController>("qa", "qa", 8, 8);
    if (!runtime->open(test.opt.rate)) throw std::runtime_error("audio stream open failed");
    runtime->attachController(8, device);
    test.configure(*device);
    // This worker supplies the audio clock in place of a system audio host.
    // Request responsive scheduling for this process's callback thread only.
#if defined(__APPLE__)
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0) != 0)
        throw std::runtime_error("cannot set audio simulation thread QoS");
#elif defined(_WIN32)
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL))
        throw std::runtime_error("cannot set audio simulation thread priority");
#endif
    const auto start = Clock::now();
    std::array<float, 512 * 16> samples{};
    auto due = start;
    while (due < start + std::chrono::milliseconds(test.opt.durationMs)) {
        const unsigned count = 128u << (test.packets % 3);
        std::this_thread::sleep_until(due);
        if (test.trigger("stall")) std::this_thread::sleep_for(90ms);
        const auto wake = Clock::now();
        const auto late = std::chrono::duration_cast<std::chrono::microseconds>(wake - due).count();
        test.maxAudioWakeMs = std::max(test.maxAudioWakeMs, late / 1000.0);
        test.wire.note("wake_us", test.position, count, late);
        const auto renderStart = Clock::now();
        host->render(samples.data(), count, 16, 10ms);
        const auto renderTime = std::chrono::duration<double, std::milli>(Clock::now() - renderStart);
        test.maxAudioRenderMs = std::max(test.maxAudioRenderMs, renderTime.count());
        if (test.trigger("corrupt")) samples[9] = 10;
        test.admit(count, 0, test.opt.rate);
        for (unsigned i = 0; i < count; ++i) {
            auto p = test.expected();
            const std::array<float, 8> ref{p.x,p.y,p.r,p.g,p.b,p.i,p.u1,p.u2};
            for (unsigned c = 0; c < 8; ++c) {
                if (samples[i * 16 + c] != 0) test.fail("bank_leak", c);
                if (samples[i * 16 + 8 + c] != ref[c]) test.fail("channel", c);
            }
            test.advance();
        }
        due = start + std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(double(test.position) / test.opt.rate));
    }
    runtime->close();
}
}
