#pragma once

#include <string>

namespace dv::line {

// Releases entity bindings and disables the Line overlay.
void shutdown();

// True once BattleManager/ShowEntity bindings have been resolved.
bool ready();

// Human readable Line ESP state (safe to call from the render thread).
std::string status();

// ESP menu "Line" toggle. Rendering is a no-op while disabled.
void set_line_enabled(bool enabled);
bool line_enabled();

// Draws the Line overlay. Call once per frame between ImGui::NewFrame() and
// ImGui::Render(); safe to call before the backend is ready.
void render();

}  // namespace dv::line
