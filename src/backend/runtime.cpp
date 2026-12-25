#include "runtime.h"

#include <atomic>
#include <chrono>

#include "app/platform/platform.h"
#include "droneview/backend.h"
#include "droneview/frontend.h"
#include "input_hook.h"
#include "overlay_hook.h"

namespace dv::runtime {
namespace {

constexpr const char* kTag = "droneview";
// Let the game settle after the checks pass before the overlay starts drawing
// during a cold launch.
constexpr auto kArmDelay = std::chrono::seconds(4);

std::atomic<bool> g_initialized{false};
std::atomic<bool> g_was_battle{false};
std::atomic<bool> g_armed{false};
std::chrono::steady_clock::time_point g_armed_at{};

}  // namespace

bool ensure_ui() {
    const bool runtime_ready = g_initialized.load(std::memory_order_acquire);
    if (runtime_ready && frontend::initialized()) {
        return true;
    }
    if (!frontend::initialize("droneview.ini", "droneview_.txt")) {
        app::platform::log_error(kTag, "frontend init failed");
        return false;
    }
    if (!runtime_ready) {
        g_initialized.store(true, std::memory_order_release);
        app::platform::log_info(kTag, "UI initialized; Drone View menu active");
    } else {
        app::platform::log_info(kTag, "UI reinitialized for new EGL context");
    }
    return true;
}

void frame() {
    if (!g_initialized.load(std::memory_order_acquire)) {
        return;
    }
    frontend::frame();
}

bool ui_ready() {
    return g_initialized.load(std::memory_order_acquire);
}

void tick() {
    if (!backend::initial_checks_passed()) {
        overlay::set_level(0);
        return;
    }

    // Install the Unity input hook once libunity is up. This used to happen on
    // the render thread.
    static bool input_done = false;
    if (!input_done && input::install()) {
        input_done = true;
    }

    if (!g_armed.load(std::memory_order_acquire)) {
        g_armed_at = std::chrono::steady_clock::now();
        g_armed.store(true, std::memory_order_release);
    }

    const bool battle = backend::in_battle();
    if (battle) {
        overlay::set_level(2);
    } else if (std::chrono::steady_clock::now() - g_armed_at < kArmDelay) {
        overlay::set_level(0);
    } else {
        overlay::set_level(1);
    }

    // Match over: drop every overlay before the scoreboard scene unloads.
    if (g_was_battle.exchange(battle, std::memory_order_acq_rel) && !battle) {
        frontend::request_overlays_off();
        app::platform::log_info(kTag, "match ended; overlays forced off");
    }
}

void shutdown() {
    overlay::shutdown();
    if (!g_initialized.load(std::memory_order_acquire)) {
        return;
    }
    backend::shutdown();
    frontend::shutdown();
    g_initialized.store(false, std::memory_order_release);
    g_armed.store(false, std::memory_order_release);
}

}  // namespace dv::runtime
