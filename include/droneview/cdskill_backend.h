#pragma once

#include <string>

namespace dv::cdskill {

// Releases entity bindings and disables the Player CD Skill overlay.
void shutdown();

// True once BattleManager/ShowEntity/ShowCoolDownComp bindings resolved.
bool ready();

// Human readable Player CD Skill state (safe to call from the render thread).
std::string status();

// ESP menu "Player CD Skill" toggle. Rendering is a no-op while disabled.
void set_enabled(bool enabled);
bool enabled();

// Draws the three enemy skill cooldowns above each live enemy hero's head:
// a green dot when a skill is ready, or the remaining seconds when cooling.
// Call once per frame between ImGui::NewFrame() and ImGui::Render().
void render();

}  // namespace dv::cdskill
