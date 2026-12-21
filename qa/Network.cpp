#include "libera/net/NetConfig.hpp"
#include "libera/etherdream/EtherDreamController.hpp"
#include "libera/lasercubenet/LaserCubeNetController.hpp"
#include "libera/liberaprotocol/LiberaProtocolController.hpp"
#include "libera/protocol/Receiver.hpp"
#include "libera/protocol/Sender.hpp"
#include "libera/protocol/Codec.hpp"
#include "Probe.hpp"
#include "libera/lasercubenet/LaserCubeNetConfig.hpp"
#include <stdexcept>
#ifndef _WIN32
#include <poll.h>
#include <cerrno>
#endif

namespace qa {
namespace {
using namespace libera::net;
using Byte = unsigned char;
const auto local = asio::ip::address_v4::loopback();

// Sleeping between polls rounds a sub-millisecond interval up to one or
// more scheduler ticks on Windows. Wake on receipt instead. The timeout is
// only a stop check when the sender is idle or the handshake fails.
template<typename Socket>
void waitForInput(Socket& socket) {
#ifdef _WIN32
    WSAPOLLFD descriptor{socket.native_handle(), POLLRDNORM, 0};
    if (WSAPoll(&descriptor, 1, 10) == SOCKET_ERROR)
        throw std::system_error(WSAGetLastError(), std::system_category(), "WSAPoll");
#else
    pollfd descriptor{socket.native_handle(), POLLIN, 0};
    if (::poll(&descriptor, 1, 10) < 0 && errno != EINTR)
        throw std::system_error(errno, std::generic_category(), "poll");
#endif
}

unsigned le32(const Byte* data) { return le16(data) | le16(data + 2) << 16; }

int fullness(const Probe& test) {
    auto seconds = std::chrono::duration<double>(test.playUntil - Clock::now()).count();
    return int(std::lround(std::max(0.0, seconds) * test.opt.rate));
}

// Keep the receiver alive during orderly stop. Join before accessing its
// counters or ring from the controlling thread, including failed handshakes.
template<class Device, class Info, class Receive>
void exercise(Probe& test, Device& device, const Info& info, Receive receive) {
    std::atomic<bool> running{true};
    std::exception_ptr failure;
    std::thread server([&] {
        try {
            receive(running);
        } catch (...) {
            failure = std::current_exception();
        }
    });
    try {
        static_cast<Controller&>(device).setPointRate(test.opt.rate);
        if (!device.connect(info)) throw std::runtime_error("loopback handshake failed");
        test.configure(device);
        device.startThread();
        std::this_thread::sleep_for(std::chrono::milliseconds(test.opt.durationMs));
        device.stopThread();
    } catch (...) {
        running = false;
        server.join();
        if (failure) std::rethrow_exception(failure);
        throw;
    }
    running = false;
    server.join();
    if (failure) std::rethrow_exception(failure);
    test.driverErrors(device);
}

void cube(Probe& test) {
    using namespace libera::lasercubenet;
    asio::io_context io;
    udp::socket data(io, {local, 0}), command(io, {local, 0});
    LaserCubeNetConfig::DATA_PORT = data.local_endpoint().port();
    LaserCubeNetConfig::COMMAND_PORT = command.local_endpoint().port();
    LaserCubeNetController device;
    LaserCubeNetStatus status{};
    status.ipAddress = local.to_string();
    status.bufferMax = status.bufferFree = 4096;
    status.pointRateMax = 60000;
    status.serialNumber = "qa";
    exercise(test, device, LaserCubeNetControllerInfo(status), [&](const auto& running) {
        std::array<Byte, 2048> buffer{};
        auto bytes = buffer.data();
        unsigned rate = 0;
        udp::endpoint peer;
        while (running || data.available()) {
            if (command.available()) {
                auto n = command.receive_from(asio::buffer(buffer), peer);
                if (n != 5 || bytes[0] != 0x82) test.fail("command");
                else rate = le32(bytes + 1);
                continue;
            }
            if (!data.available()) {
                waitForInput(data);
                continue;
            }
            const auto n = data.receive_from(asio::buffer(buffer), peer);
            if (!peer.address().is_loopback()) continue;
            if (n < 14 || n > 1404 || (n - 4) % 10 || le16(bytes) != 0xa9) {
                test.fail("packet_format", n);
                continue;
            }
            test.check(bytes[2], test.packets % 256, "sequence");
            if (test.trigger("corrupt")) bytes[4] ^= 16;
            test.admit((n - 4) / 10, 4096, rate, digest(bytes, n));
            for (size_t i = 4; i < n; i += 10) {
                auto p = test.expected();
                test.check(le16(bytes + i), std::lround((1 - p.x) * 2047.5), "x");
                test.check(le16(bytes + i + 2), std::lround((p.y + 1) * 2047.5), "y");
                test.check(le16(bytes + i + 4), std::lround(p.r * 4095), "r");
                test.check(le16(bytes + i + 6), std::lround(p.g * 4095), "g");
                test.check(le16(bytes + i + 8), std::lround(p.b * 4095), "b");
                test.advance();
            }
            test.jitter();
            if (test.trigger("lost_ack")) continue;
            if (test.trigger("delay")) std::this_thread::sleep_for(12ms);
            const int space = test.trigger("bad_buffer") ? 0 : std::max(0, 4096 - fullness(test));
            const Byte ack[] = {0x8a, bytes[2], Byte(space), Byte(space >> 8)};
            data.send_to(asio::buffer(ack), peer);
            test.wire.note("ack", test.position, space, bytes[2]);
        }
    });
}

void verify16(Probe& test, int x, int y, unsigned r, unsigned g, unsigned b, unsigned intensity,
              unsigned u1, unsigned u2, bool fullNegativeRange) {
    auto xy = [=](float v) { return fullNegativeRange && v == -1 ? -32768L : std::lround(v * 32767.f); };
    auto p = test.expected();
    test.check(x, xy(p.x), "x");
    test.check(y, xy(p.y), "y");
    test.check(r, std::lround(p.r * 65535.f), "r");
    test.check(g, std::lround(p.g * 65535.f), "g");
    test.check(b, std::lround(p.b * 65535.f), "b");
    test.check(intensity, std::lround(p.i * 65535.f), "i");
    test.check(u1, std::lround(p.u1 * 65535.f), "u1");
    test.check(u2, std::lround(p.u2 * 65535.f), "u2");
    test.advance();
}

void ether(Probe& test, tcp::socket& socket, const std::atomic<bool>& running) {
    bool began = false;
    unsigned state = 0, rate = 0, queued = 0;
    auto ack = [&](Byte op) {
        const unsigned level = state == 2 ? fullness(test) : queued;
        std::array<Byte, 22> reply{'a', op, 0, 0, Byte(state)};
        reply[12] = Byte(level);
        reply[13] = Byte(level >> 8);
        reply[14] = Byte(rate);
        reply[15] = Byte(rate >> 8);
        asio::write(socket, asio::buffer(reply));
        test.wire.note("ack", test.position, level, op);
    };
    auto read = [&](Byte* data, size_t n) {
        // TCP may split a header or payload over several reads.
        while (n) {
            if (!running) return false;
            if (!socket.available()) {
                waitForInput(socket);
                continue;
            }
            const size_t readCount = socket.read_some(asio::buffer(data, n));
            data += readCount;
            n -= readCount;
        }
        return true;
    };
    ack('?');
    std::array<Byte, 18 * 4096> bytes{};
    auto data = bytes.data();
    while (read(data, 1)) {
        const auto op = data[0];
        if (op == 'p' || op == 's' || op == 'c') {
            queued = rate = 0;
            state = op == 'p' ? 1 : 0;
        } else if (op == 'q' || op == 'b') {
            const int n = op == 'q' ? 4 : 6;
            if (!read(data, n)) break;
            rate = le32(data + n - 4);
            test.check(rate, test.opt.rate, "rate");
            if (op == 'b') {
                test.check(state, 1, "prepare");
                if (!queued) test.fail("empty_begin");
                began = true;
                state = 2;
                test.playUntil = Clock::now() + std::chrono::microseconds(1000000LL * queued / test.opt.rate);
            }
        } else if (op == 'd') {
            if (!read(data, 2)) break;
            const auto count = le16(data);
            if (!count || count > 4096 || !state) {
                test.fail("invalid_data", count);
                return;
            }
            if (!read(data, 18 * count)) break;
            if (test.trigger("corrupt")) data[2] ^= 1;
            test.admit(count, 4096, test.opt.rate, digest(data, 18 * count));
            if (state == 1) queued += count;
            for (unsigned i = 0; i < count; ++i) {
                const auto p = data + 18 * i;
                if (le16(p) && (i || le16(p) != 0x8000)) test.fail("control");
                verify16(test, int16_t(le16(p+2)), int16_t(le16(p+4)), le16(p+6), le16(p+8),
                         le16(p+10), le16(p+12), le16(p+14), le16(p+16), false);
            }
            test.jitter();
            if (test.trigger("delay")) std::this_thread::sleep_for(12ms);
        } else if (op != '?') {
            test.fail("opcode", op);
            return;
        }
        ack(op);
    }
    if (!began) test.fail("no_begin");
}

void protocol(Probe& test, tcp::socket& socket, const std::atomic<bool>& running, bool frames) {
    using namespace libera::protocol;
    Sender sender(2);
    Receiver receiver(2);
    ReceiverCallbacks callbacks;
    uint32_t sequence = 1, remaining = 0;
    uint64_t frame = 1;
    callbacks.onError = [&](const auto&) { test.fail("format"); };
    callbacks.onRecord = [&](const Record& record) {
        test.check(record.sequence, sequence++, "sequence");
        if (record.type == RecordType::Ping && record.payload.size() == 8)
            asio::write(socket, asio::buffer(sender.makePong(readUInt64(record.payload.data()))));
        if (record.type == RecordType::Points)
            test.wire.note("payload", test.position, record.payload.size(),
                           digest(record.payload.data(), record.payload.size()));
    };
    callbacks.onHello = [&](const Hello& hello) {
        Accept accept;
        accept.acceptedStreamMode = hello.requestedStreamMode;
        accept.acceptedUserChannelCount = 2;
        accept.defaultPointRate = test.opt.rate;
        accept.maxPointRate = 60000;
        accept.maxFramePointCount = test.opt.rate / 100;
        accept.maxRecordPayloadSize = 1024;
        accept.sessionId = 42;
        asio::write(socket, asio::buffer(sender.makeAccept(accept)));
    };
    callbacks.onFrameMarker = [&](const FrameMarker& marker) {
        test.check(remaining, 0, "incomplete");
        test.check(marker.frameId, frame++, "frame");
        test.check(marker.pointRate, test.opt.rate, "rate");
        remaining = marker.framePointCount;
        test.wire.note("frame", marker.frameId, remaining);
    };
    callbacks.onPoints = [&](const auto& points) {
        bool corrupt = test.trigger("corrupt");
        test.admit(points.size(), 0, test.opt.rate);
        if (frames) {
            if (points.size() > remaining) test.fail("frame_overrun");
            else remaining -= points.size();
        }
        for (const auto& p : points) {
            if (p.user.size() != 2) { test.fail("user_channels"); return; }
            verify16(test, p.x + int(corrupt), p.y, p.r, p.g, p.b, p.i, p.user[0], p.user[1], true);
            corrupt = false;
        }
    };
    receiver.setCallbacks(callbacks);
    std::array<Byte, 8192> buf{};
    while (running || socket.available()) {
        if (!socket.available()) {
            waitForInput(socket);
            continue;
        }
        receiver.feed(buf.data(), socket.read_some(asio::buffer(buf)));
    }
    test.check(remaining, 0, "truncated_frame");
}
}

void network(Probe& test) {
    using namespace libera;
    if (test.opt.driver == "lasercube-net") return cube(test);
    asio::io_context io;
    tcp::acceptor listener(io, {local, 0});
    listener.non_blocking(true);
    auto port = listener.local_endpoint().port();
    auto receive = [&](const auto& running) {
        tcp::socket peer(io);
        while (running) {
            std::error_code ec;
            listener.accept(peer, ec);
            if (!ec) break;
            if (ec != asio::error::would_block) throw std::system_error(ec);
            waitForInput(listener);
        }
        if (!running) return;
        peer.set_option(tcp::no_delay(true));
        if (test.opt.driver == "etherdream") ether(test, peer, running);
        else protocol(test, peer, running, test.opt.driver == "libera");
    };
    if (test.opt.driver == "etherdream") {
        etherdream::EtherDreamController device;
        etherdream::EtherDreamControllerInfo info("qa", "qa", local.to_string(), port, 4096, "", 60000);
        exercise(test, device, info, receive);
    } else if (test.opt.driver == "libera" || test.opt.driver == "libera-raw") {
        protocol::DiscoveryAdvertisement ad;
        ad.endpointId = ad.displayName = "qa";
        ad.tcpPort = port;
        ad.maxUserChannelCount = 2;
        ad.maxPointRate = 60000;
        ad.supportedStreamModes = protocol::streamModeMask(test.opt.driver == "libera"
            ? protocol::StreamMode::FrameByCount : protocol::StreamMode::RawPointStream);
        liberaprotocol::LiberaProtocolController device;
        liberaprotocol::LiberaProtocolControllerInfo info(ad, local.to_string());
        exercise(test, device, info, receive);
    } else throw std::runtime_error("unsupported driver");
}
} // namespace qa
