#include "Probe.hpp"
#include "ndi/NdiController.hpp"
#include "ndi/NdiSender.hpp"

namespace {
using namespace qa;
struct VideoSession {
    Probe& test;
    ofxLaser::ndi::NdiController& device;
    unsigned fps = 60;

    // Feed one queued frame at a time. Alternate pure colours, then a dark
    // frame so a stuck picture or leaking channel is immediately visible.
    void enqueue() {
        libera::core::Frame frame;
        auto n = unsigned(std::lround(double(test.opt.rate) / fps));
        frame.points.resize(n);
        auto phase = (test.packets + test.opt.seed) % 4;
        for (unsigned i = 0; i < n; ++i) {
            auto& p = frame.points[i];
            p.x = 1.5f * i / (n - 1) - .75f;
            p.y = 0;
            p.r = phase == 0;
            p.g = phase == 1;
            p.b = phase == 2;
        }
        test.input.note("frame", test.packets, n, phase);
        ++test.generated;
        if (!device.sendFrame(std::move(frame))) test.fail("queue");
    }

    void receive(const ofxLaser::video::VideoFrame& frame, int rate) {
        test.check(rate, fps, "fps");
        if (frame.width != 160 || frame.height != 90 || frame.strideBytes != 640 ||
            frame.pixels.size() != 57600 || frame.pixelFormat != ofxLaser::video::PixelFormat::Bgra) {
            test.fail("format");
            return;
        }
        const auto phase = (test.packets + test.opt.seed) % 4;
        std::array<unsigned, 3> lit{};
        for (int y = 0; y < frame.height; ++y) {
            for (int x = 0; x < frame.width; ++x) {
                size_t i = y * frame.strideBytes + x * 4;
                for (int c = 0; c < 3; ++c) {
                    if (frame.pixels[i + 2 - c] < 32) continue;
                    ++lit[c];
                    if (y < 39 || y > 50 || x < 15 || x > 145) test.fail("geometry", x, y);
                }
            }
        }
        if (test.trigger("corrupt")) lit[(phase + 1) % 3] += 200;
        for (unsigned c = 0; c < 3; ++c)
            if ((phase == c && lit[c] < 80) || (phase != c && lit[c])) test.fail("pixel", c, lit[c]);
        test.admit(1, 0, fps, digest(frame.pixels.data(), frame.pixels.size()), fps);
        test.advance();
        enqueue();
    }
};
VideoSession* session = nullptr;
}

// Capture BGRA at the runtime boundary. Never open an NDI sender.
namespace ofxLaser::ndi::detail {
struct NdiSender::Impl { bool open = false; };
NdiSender::NdiSender() : impl(std::make_unique<Impl>()) {}
NdiSender::~NdiSender() = default;
bool NdiSender::open(const NdiOutputConfiguration&, std::string&) { return impl->open = true; }
void NdiSender::close() { impl->open = false; }
bool NdiSender::isOpen() const { return impl->open; }
std::optional<int> NdiSender::connectedReceiverCount() const { return impl->open ? 1 : 0; }
bool NdiSender::sendVideo(const video::VideoFrame& frame, int frameRate, std::string&) {
    session->receive(frame, frameRate);
    return true;
}
}

void qa::ndi(Probe& test) {
    ofxLaser::ndi::NdiOutputConfiguration config;
    config.width = 160;
    config.height = 90;
    config.pointRate = test.opt.rate;
    ofxLaser::ndi::NdiController device(config);
    VideoSession video{test, device};
    session = &video;
    device.setArmed(true);
    video.enqueue();
    device.startThread();
    std::this_thread::sleep_for(std::chrono::milliseconds(test.opt.durationMs));
    device.stopThread();
    test.driverErrors(device);
    session = nullptr;
}
