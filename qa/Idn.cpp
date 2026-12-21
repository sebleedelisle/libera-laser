#include "libera/net/NetConfig.hpp"
#include "libera/idn/IdnController.hpp"
#include "Probe.hpp"
#include <stdexcept>

namespace {
using namespace qa;
using namespace libera::net;

unsigned big16(const uint8_t* bytes) { return unsigned(bytes[0]) * 256 + bytes[1]; }
uint32_t big32(const uint8_t* bytes) { return big16(bytes) << 16 | big16(bytes + 2); }

// Substitute only the SDK device list and transmit thread. The controller,
// SDK frame packing, fragmentation, timestamps and UDP writes are real.
struct IdnBus {
    Probe& test;
    asio::io_context io;
    udp::socket receiver{io, {asio::ip::address_v4::loopback(), 0}};
    udp::socket sender{io, udp::v4()};
    IDNCONTEXT ctx{};
    std::array<uint8_t, IDN_BUFFER_SIZE> first{}, second{};
    Clock::time_point ready{};
    uint32_t nextTimestamp = 0;
    uint16_t sequence = 0;

    explicit IdnBus(Probe& probe) : test(probe) {
        // SDK discovery normally initialises the Windows performance counter.
        if (plt_validateMonoTime() != 0) throw std::runtime_error("IDN clock unavailable");
        ctx.fdSocket = static_cast<int>(sender.native_handle());
        ctx.serverSockAddr.sin_family = AF_INET;
        ctx.serverSockAddr.sin_port = htons(receiver.local_endpoint().port());
        ctx.serverSockAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ctx.bufferLen = first.size();
        ctx.bufferPtr = first.data();
        ctx.queuedBufferPtr = second.data();
        ctx.packetNumFragments = 1;
        ctx.serviceId = 1;
        ctx.isStoppedOrTimeout = true;
    }

    void decode(uint8_t* bytes, size_t length) {
        if (length < 16 || bytes[0] != 0x40 || big16(bytes + 4) != length - 4) {
            test.fail("header", length);
            return;
        }
        const auto tag = big16(bytes + 6);
        size_t offset = (tag & 0x4000) ? 60 : 16;
        if ((tag & 0xbfff) != 0x8001 || length <= offset || (length - offset) % 20) {
            test.fail("chunk", length);
            return;
        }
        if (offset == 60) {
            test.check(bytes[12], 10, "descriptor_count");
            test.check(bytes[14], 1, "service");
        } else if (!test.packets) test.fail("missing_config");
        const unsigned count = (length - offset) / 20;
        const auto stamp = big32(bytes + 8);
        auto duration = big32(bytes + offset - 4) & 0xffffff;
        test.check(duration, count * 1000000 / test.opt.rate, "duration");
        if (test.packets) test.check(stamp, nextTimestamp, "timestamp");
        nextTimestamp = stamp + duration;
        const auto number = big16(bytes + 2);
        if (test.trigger("loss")) {
            test.position += count;
            return;
        }
        if (test.trigger("reorder")) {
            // Deliver the next datagram first. Reorder at the receiver boundary.
            held.assign(bytes, bytes + length);
            nextTimestamp = stamp;
            return;
        }
        test.check(number, sequence, "sequence");
        sequence = uint16_t(number + 1);
        if (test.trigger("corrupt")) bytes[offset + 4] ^= 1;
        test.admit(count, 0, test.opt.rate, digest(bytes, length));
        test.wire.note("timestamp", stamp, duration, number);
        for (auto i = offset; i < length; i += 20) {
            auto p = test.expected();
            auto xy = [](float value) { return std::lround((value + 1.f) * 32767.5f) - 32768; };
            test.check(int16_t(big16(bytes + i)), xy(p.x), "x");
            test.check(int16_t(big16(bytes + i + 2)), xy(p.y), "y");
            const float channels[] = {p.r,p.g,p.b,p.i,p.u1,p.u2,0,0};
            for (int c = 0; c < 8; ++c)
                test.check(big16(bytes + i + 4 + 2*c), std::lround(channels[c] * 65535), "channel");
            test.advance();
        }
        if (!held.empty()) {
            auto pending = std::move(held);
            held.clear();
            decode(pending.data(), pending.size());
        }
    }

    std::vector<uint8_t> held;
    int submit(unsigned rate, HeliosPointExt* points, unsigned count) {
        if (count > HELIOS_MAX_POINTS_IDN || idnOpenFrameExtended(&ctx, false)) return -1;
        ctx.queuedFrameScanSpeed = rate;
        for (unsigned i = 0; i < count; ++i) {
            auto& p = points[i];
            if (idnPutSampleExtended(&ctx, int16_t(p.x - 32768), int16_t(p.y - 32768),
                                     p.r,p.g,p.b,p.i,p.user1,p.user2,p.user3,p.user4)) return -1;
        }
        ctx.frameReady = true;
        ctx.isStoppedOrTimeout = false;
        ready = test.playUntil;
        test.jitter();
        if (test.trigger("stall")) std::this_thread::sleep_for(90ms);
        do {
            if (idnPushFrame(&ctx)) return -1;
            std::array<uint8_t, 1500> packet{};
            auto until = Clock::now() + 100ms;
            while (!receiver.available()) {
                if (Clock::now() >= until) return -1;
                std::this_thread::sleep_for(50us);
            }
            auto length = receiver.receive(asio::buffer(packet));
            decode(packet.data(), length);
        } while (ctx.sendBufferPosition);
        return HELIOS_SUCCESS;
    }
};

// One IDN session per worker process. Set before launching the driver thread.
IdnBus* bus = nullptr;
}

HeliosDac::HeliosDac() = default;
HeliosDac::~HeliosDac() = default;
int HeliosDac::Stop(unsigned) { return HELIOS_SUCCESS; }
int HeliosDac::GetIsClosed(unsigned) { return 0; }
int HeliosDac::GetStatus(unsigned) { return qa::Clock::now() >= bus->ready; }
int HeliosDac::GetFirmwareVersion(unsigned) { return 1; }
int HeliosDac::GetName(unsigned, char* name) { *name = 0; return HELIOS_SUCCESS; }
int HeliosDac::SetName(unsigned, char*) { return -1; }
int HeliosDac::WriteFrameExtended(unsigned, unsigned rate, unsigned, HeliosPointExt* points, unsigned count) {
    return bus->submit(rate, points, count);
}

void qa::idn(Probe& test) {
    auto session = std::make_unique<IdnBus>(test);
    bus = session.get();
    libera::idn::IdnController device(std::make_shared<HeliosDac>(), 0);
    test.run(device);
    bus = nullptr;
}
