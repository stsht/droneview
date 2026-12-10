#pragma once

#include <string>

struct ImDrawList;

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

// Shared HeroHead atlas helpers used by player overlays.
int portrait_slot_for_name(const std::string& name);
bool draw_portrait(ImDrawList* draw, int slot, float center_x, float center_y,
                   float size, float rounding);

// Draws the Hero (icon + name) overlay for enemy heroes. Call once per frame
// between ImGui::NewFrame() and ImGui::Render(); safe to call before the
// backend is ready.
void render();

}  // namespace dv::heroes
