#include "Probe.hpp"
#include "libera/plugin/PluginController.hpp"
#include "plugin/PluginSettingsInternal.hpp"
#include <stdexcept>

// No filesystem-backed settings or third party binaries in this fixture.
namespace libera::plugin {
bool applySavedControllerSettings(PluginController&, std::string*) { return true; }
}

namespace qa {
namespace {
struct Fixture {
    Probe& test;
    bool armed = false;
    unsigned rate = 0;
    Clock::time_point ready{};
};

libera_status_t send(void* handle, const libera_point_t* points, uint32_t count) {
    auto& plugin = *static_cast<Fixture*>(handle);
    auto& test = plugin.test;
    if (!plugin.armed) test.fail("unarmed");
    if (test.trigger("stall")) std::this_thread::sleep_for(90ms);
    bool corrupt = test.trigger("corrupt");
    plugin.ready = test.playUntil;
    test.admit(count, test.opt.driver == "plugin" ? 1024 : 0, plugin.rate,
               digest(reinterpret_cast<const unsigned char*>(points), sizeof(*points) * count));
    for (unsigned i = 0; i < count; ++i) {
        const auto& p = points[i];
        const auto ref = test.expected();
        test.check(p.x + int(corrupt), int(ref.x * 32767), "x");
        test.check(p.y, int(ref.y * 32767), "y");
        test.check(p.r, int(ref.r * 65535), "r");
        test.check(p.g, int(ref.g * 65535), "g");
        test.check(p.b, int(ref.b * 65535), "b");
        test.check(p.i, int(ref.i * 65535), "i");
        test.check(p.u1, int(ref.u1 * 65535), "u1");
        test.check(p.u2, int(ref.u2 * 65535), "u2");
        test.advance();
        corrupt = false;
    }
    return LIBERA_OK;
}
}

void plugin(Probe& test) {
    Fixture fixture{test};
    libera_plugin_api_t api{};
    api.plugin_id = "qa";
    api.connect_controller = [](void* backend, const libera_controller_info_t*, libera_host_ctx_t) {
        return backend;
    };
    api.destroy_controller = [](void*) {};
    api.set_point_rate = [](void* h, uint32_t rate) { static_cast<Fixture*>(h)->rate = rate; };
    api.set_armed = [](void* h, bool armed) { static_cast<Fixture*>(h)->armed = armed; };
    if (test.opt.driver == "plugin") {
        api.send_points = send;
        api.get_buffer_state = [](void* h, libera_buffer_state_t* state) {
            const auto& plugin = *static_cast<Fixture*>(h);
            auto left = std::chrono::duration<double>(plugin.test.playUntil - Clock::now()).count();
            state->points_in_buffer = int(std::lround(std::max(0.0, left) * plugin.rate));
            state->total_buffer_points = 1024;
            return 0;
        };
    } else {
        api.send_frame = send;
        api.get_frame_requirements = [](void* h, libera_frame_requirements_t* req) {
            auto& plugin = *static_cast<Fixture*>(h);
            if (Clock::now() < plugin.ready) return LIBERA_ERR_BUSY;
            req->preferred_point_count = req->maximum_points_required = plugin.rate / 100;
            return LIBERA_OK;
        };
    }
    libera_controller_info_t info{};
    info.max_point_rate = 60000;
    auto device = std::make_shared<libera::plugin::PluginController>(&api, &fixture, info);
    if (!device->open()) throw std::runtime_error("test plugin failed to open");
    test.run(*device);
    if (fixture.armed) test.fail("shutdown");
}
} // namespace qa
