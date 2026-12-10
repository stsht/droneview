#pragma once

#include <string>

namespace dv::alert {

// Releases entity bindings and disables the Player Alert overlay. The shared
// Hero portrait atlas is owned by the Hero backend and is not destroyed here.
void shutdown();

// True once BattleManager/ShowEntity bindings have been resolved.
bool ready();

// Human readable Player Alert state (safe to call from the render thread).
std::string status();

// ESP menu "Player Alert" toggle. Rendering is a no-op while disabled.
void set_alert_enabled(bool enabled);
bool alert_enabled();

// Draws screen-edge direction indicators (hero portrait + [N M]) for every
// nearby off-screen enemy hero within 15 m. Call once per frame between
// ImGui::NewFrame() and ImGui::Render(); safe to call before ready.
void render();

}  // namespace dv::alert
