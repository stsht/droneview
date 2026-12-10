#pragma once

#include <string>

namespace dv::health {

// Releases entity bindings and disables the Health overlay.
void shutdown();

// True once BattleManager/ShowEntity bindings have been resolved.
bool ready();

// Human readable Health ESP state (safe to call from the render thread).
std::string status();

// ESP menu "Health" toggle. Rendering is a no-op while disabled.
void set_health_enabled(bool enabled);
bool health_enabled();

// Draws a red health bar above every live enemy hero. Call once per frame
// between ImGui::NewFrame() and ImGui::Render(); safe to call before ready.
void render();

}  // namespace dv::health
