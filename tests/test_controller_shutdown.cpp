#include "libera/idn/IdnController.hpp"

#include <array>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

namespace {
class TestStream : public libera::core::LaserControllerStreaming {
public:
    std::atomic<int> exits{0};
    void run() override {
        while (running.load()) std::this_thread::yield();
        ++exits;
    }
};
}

int main() {
    using namespace std::chrono_literals;
    using Controller = libera::idn::IdnController;
    // No SDK or network endpoint is needed. Each worker sleeps until its
    // next check and must wake on shutdown, including an immediate stop.
    std::array<std::unique_ptr<Controller>, 8> hub;
    for (unsigned i = 0; i < hub.size(); ++i) {
        hub[i] = std::make_unique<Controller>(nullptr, i);
        hub[i]->startHealthMonitoring();
    }
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    for (auto& dac : hub) {
        while (dac->healthSnapshot().lastPingResult != Controller::HealthProbeResult::InvalidEndpoint) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::cerr << "Health check failed to start\\n";
                return 1;
            }
            std::this_thread::sleep_for(1ms);
        }
    }
    for (auto& dac : hub) dac->stopHealthMonitoring();
    for (auto& dac : hub) {
        dac->startHealthMonitoring();
        dac->stopHealthMonitoring();
        dac->stopHealthMonitoring();
    }

    TestStream stream;
    for (int cycle = 1; cycle <= 8; ++cycle) {
        stream.startThread();
        stream.stopThread();
        stream.stopThread();
        if (stream.exits.load() != cycle) {
            std::cerr << "Each worker must finish exactly once before reuse\\n";
            return 1;
        }
    }
    return 0;
}
