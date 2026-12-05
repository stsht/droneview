#include "droneview/minimap_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace dv::minimap {
namespace {

std::atomic<bool> g_enabled{false};

float g_pos_x = 80.0f;
float g_pos_y = 40.0f;
float g_width = 300.0f;
float g_height = 300.0f;
float g_icon_size = 38.0f;

float safe_value(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

}  // namespace

void set_enabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_relaxed);
}

void render() {
    // Renderer will be connected after minimap data and coordinates
    // are validated. This stage only establishes the backend state.
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
}

void shutdown() {
    g_enabled.store(false, std::memory_order_relaxed);
}

void set_position(float x, float y) {
    g_pos_x = safe_value(x, g_pos_x);
    g_pos_y = safe_value(y, g_pos_y);
}

void set_size(float width, float height) {
    g_width = std::max(50.0f, safe_value(width, g_width));
    g_height = std::max(50.0f, safe_value(height, g_height));
}

void set_icon_size(float size) {
    g_icon_size = std::clamp(safe_value(size, g_icon_size),
                             8.0f, 80.0f);
}

}  // namespace dv::minimap
