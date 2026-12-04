#pragma once

#include <string>

namespace dv::heroes {

// Releases entity bindings, the hero head atlas texture, and disables the
// Hero overlay.
void shutdown();

// Forgets the atlas texture without GL calls. Call when the EGL context is
// recreated; the next render builds a new texture in the new context.
void reset_for_context_loss();

// True once BattleManager/ShowEntity bindings have been resolved.
bool ready();

// Human readable Hero ESP state (safe to call from the render thread).
std::string status();

// ESP menu "Hero" toggle. Rendering is a no-op while disabled.
void set_heroes_enabled(bool enabled);
bool heroes_enabled();

// Draws the Hero (icon + name) overlay for enemy heroes. Call once per frame
// between ImGui::NewFrame() and ImGui::Render(); safe to call before the
// backend is ready.
void render();

}  // namespace dv::heroes
