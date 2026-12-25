#pragma once

namespace dv::runtime {

// Called from the eglSwapBuffers replacement. Initializes the frontend once
// the game's GL context is valid; safe to call every frame.
bool ensure_ui();

// Called from the eglSwapBuffers replacement after ensure_ui() succeeded.
void frame();

bool ui_ready();

// Called from the background thread roughly 4x/s. Drives the overlay level
// (idle / icon / full) from the initial checks and the live match state, and
// requests the overlays off as soon as a match ends.
void tick();

void shutdown();

}  // namespace dv::runtime
