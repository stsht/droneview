#pragma once

#include <string>

namespace dv::cdspell {

// Releases entity bindings and disables the Player CD Spell overlay.
void shutdown();

// True once BattleManager/ShowEntity/ShowCoolDownComp bindings resolved.
bool ready();

// Human readable Player CD Spell state (safe to call from the render thread).
std::string status();

// ESP menu "Player CD Spell" toggle. Rendering is a no-op while disabled.
void set_enabled(bool enabled);
bool enabled();

// Draws each live enemy hero's battle-spell cooldown above the head, to the
// left of the ultimate indicator: a blue dot when the spell is ready, or the
// remaining seconds when cooling. Call once per frame between
// ImGui::NewFrame() and ImGui::Render().
void render();

}  // namespace dv::cdspell
