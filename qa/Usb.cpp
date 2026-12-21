#include "Probe.hpp"
#include "libera/helios/HeliosController.hpp"
#include "libera/lasercubeusb/LaserCubeUsbController.hpp"
#include "libusb.h"
#include <cstring>
#include <stdexcept>

namespace libera::helios {
thread_local std::size_t qaRequestedFrameSize = 0;
}

// Each virtual bus belongs to a test. These are the opaque handles from
// libusb.h. No calls here enumerate, open or send to host hardware.
struct libusb_device_handle {
    qa::Probe* probe;
    unsigned command = 0, rate = 0;
    qa::Clock::time_point ready{};
    bool helios() const { return probe->opt.driver == "helios"; }
};
struct libusb_device { libusb_device_handle handle; };
struct libusb_context {
    libusb_device device;
    libusb_device* list[2] = {&device, nullptr};
};

ssize_t LIBUSB_CALL libusb_get_device_list(libusb_context* bus, libusb_device*** list) {
    *list = bus->list;
    return 1;
}
void LIBUSB_CALL libusb_free_device_list(libusb_device**, int) {}
int LIBUSB_CALL libusb_get_device_descriptor(libusb_device* dev, libusb_device_descriptor* desc) {
    desc->idVendor = dev->handle.helios() ? 0x1209 : 0x1fc9;
    desc->idProduct = dev->handle.helios() ? 0xe500 : 0x04d8;
    desc->iSerialNumber = 1;
    return 0;
}
int LIBUSB_CALL libusb_get_string_descriptor_ascii(libusb_device_handle*, uint8_t, unsigned char* out, int n) {
    if (n < 2) return LIBUSB_ERROR_OVERFLOW;
    std::memcpy(out, "QA", 2);
    return 2;
}
uint8_t LIBUSB_CALL libusb_get_bus_number(libusb_device*) { return 1; }
uint8_t LIBUSB_CALL libusb_get_device_address(libusb_device*) { return 1; }
int LIBUSB_CALL libusb_get_port_numbers(libusb_device*, uint8_t* ports, int n) {
    if (n < 1) return LIBUSB_ERROR_OVERFLOW;
    ports[0] = 2;
    return 1;
}
int LIBUSB_CALL libusb_open(libusb_device* dev, libusb_device_handle** out) {
    *out = &dev->handle;
    dev->handle.command = 0;
    return 0;
}
void LIBUSB_CALL libusb_close(libusb_device_handle*) {}
int LIBUSB_CALL libusb_claim_interface(libusb_device_handle*, int) { return 0; }
int LIBUSB_CALL libusb_release_interface(libusb_device_handle*, int) { return 0; }
int LIBUSB_CALL libusb_set_interface_alt_setting(libusb_device_handle*, int, int) { return 0; }
const char* LIBUSB_CALL libusb_error_name(int) { return "virtual USB fault"; }

int LIBUSB_CALL libusb_interrupt_transfer(libusb_device_handle* dev, unsigned char endpoint,
                                         unsigned char* data, int n, int* done, unsigned) {
    *done = 0;
    if (!dev->helios()) return LIBUSB_ERROR_PIPE;
    if (endpoint == 6 && n >= 2) {
        dev->command = data[0];
        *done = n;
        return 0;
    }
    if (endpoint != 0x83 || n < 5 || !dev->command) return LIBUSB_ERROR_TIMEOUT;
    data[0] = 0x80 | dev->command;
    data[1] = dev->command == 4 ? 6 : qa::Clock::now() >= dev->ready;
    data[2] = data[3] = data[4] = 0;
    *done = dev->command == 4 ? 5 : 2;
    dev->command = 0;
    return 0;
}

namespace {
void verifyHelios(qa::Probe& test, const unsigned char* bytes) {
    const auto p = test.expected();
    auto xy = [](double v) { return std::lround(float((v + 1) * 32767.5)) / 16; };
    auto colour = [](double v) { return std::lround(v * 65535) / 256; };
    test.check(bytes[0] * 16 + bytes[1] / 16, xy(p.x), "x");
    test.check((bytes[1] % 16) * 256 + bytes[2], xy(p.y), "y");
    test.check(bytes[3], colour(p.r), "r");
    test.check(bytes[4], colour(p.g), "g");
    test.check(bytes[5], colour(p.b), "b");
    test.check(bytes[6], colour(p.i), "i");
}
void verifyCube(qa::Probe& test, const unsigned char* bytes) {
    const auto p = test.expected();
    test.check(bytes[0], std::lround(p.r * 255), "r");
    test.check(bytes[1], std::lround(p.g * 255), "g");
    test.check(qa::le16(bytes + 2), std::lround(p.b * 255), "b");
    test.check(qa::le16(bytes + 4), std::lround((p.x + 1) * 2047.5), "x");
    test.check(qa::le16(bytes + 6), std::lround((p.y + 1) * 2047.5), "y");
}
}

int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle* dev, unsigned char endpoint,
                                    unsigned char* data, int n, int* done, unsigned) {
    auto& test = *dev->probe;
    *done = 0;
    if (!dev->helios() && endpoint == 1 && n > 0) {
        dev->command = data[0];
        if (dev->command == 0x82 && n == 5) std::memcpy(&dev->rate, data + 1, 4);
        *done = n;
        return 0;
    }
    if (!dev->helios() && endpoint == 0x81 && n == 64) {
        std::memset(data, 0, n);
        const uint32_t value = dev->command == 0x84 ? 60000 : 512;
        std::memcpy(data + 2, &value, 4);
        *done = n;
        return 0;
    }
    const int stride = dev->helios() ? 7 : 8;
    const int payload = n - (dev->helios() ? 5 : 0);
    if (endpoint != (dev->helios() ? 2 : 3) || payload <= 0 || payload % stride) {
        test.fail("bad_length", n);
        return LIBUSB_ERROR_PIPE;
    }
    int count = payload / stride;
    auto requested = dev->helios() ? int(libera::helios::qaRequestedFrameSize) : count;
    const bool shortened = dev->helios() && requested % 64 == 45;
    test.check(count, requested - int(shortened), "wire_count");
    test.wire.note("write", test.position, n);
    if (test.trigger("disconnect")) {
        test.position += requested;
        test.blankFrom = test.position;
        test.playUntil = qa::Clock::now();
        return LIBUSB_ERROR_NO_DEVICE;
    }
    if (test.trigger("timeout")) {
        // Cube retries its data write, Helios requests another frame.
        if (dev->helios()) test.position += requested;
        return LIBUSB_ERROR_TIMEOUT;
    }
    test.jitter();
    if (test.trigger("stall")) std::this_thread::sleep_for(std::chrono::milliseconds(90));
    if (test.trigger("corrupt")) data[0] ^= 128;
    if (count > 1 && test.trigger("duplicate")) std::memcpy(data + stride, data, stride);
    if (test.opt.fault == "blanking" && !test.injected) {
        for (int i = 0; i < count; ++i) {
            if ((test.position + i) % 97 == 55 && test.position + i > test.opt.rate / 1000) {
                data[i * stride + (dev->helios() ? 3 : 0)] = 255;
                ++test.injected;
                test.wire.note("blanking", test.position + i, 1);
                break;
            }
        }
    }
    if (dev->helios()) {
        dev->rate = qa::le16(data + payload);
        test.check(qa::le16(data + payload + 2), count, "count");
        test.check(data[n - 1], 2, "flags");
        dev->ready = test.playUntil;
    } else if (dev->rate) {
        // A synchronous bulk write waits for room in the firmware FIFO.
        auto roomAt = test.playUntil - std::chrono::microseconds(1000000LL * (1024 - count) / dev->rate);
        if (roomAt > qa::Clock::now()) {
            test.wire.note("backpressure", test.position, count);
            std::this_thread::sleep_until(roomAt);
        }
    }
    unsigned expectedRate = test.opt.rate;
    if (shortened) {
        expectedRate = unsigned(std::lround(double(expectedRate) * (requested - 1) / requested));
        test.wire.note("firmware_trim", test.position, requested, expectedRate);
    }
    test.admit(count, dev->helios() ? 0 : 1024, dev->rate, qa::digest(data, n), expectedRate);
    for (int i = 0; i < payload; i += stride) {
        if (dev->helios()) verifyHelios(test, data + i);
        else verifyCube(test, data + i);
        test.advance();
    }
    if (shortened) ++test.position;
    *done = n;
    test.wire.note("complete", test.position, n);
    return 0;
}

void qa::usb(Probe& test) {
    auto bus = std::make_shared<libusb_context>();
    bus->device.handle.probe = &test;
    if (test.opt.driver == "helios") {
        auto device = libera::helios::HeliosController::connectUsb(bus, std::make_shared<std::mutex>(), "1-2");
        if (!device) throw std::runtime_error("virtual Helios unavailable");
        test.run(*device);
    } else {
        libera::lasercubeusb::LaserCubeUsbController device(bus);
        if (!device.connect({"QA", "virtual cube"})) throw std::runtime_error("virtual Cube unavailable");
        test.run(device);
    }
}
