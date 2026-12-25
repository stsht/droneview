#pragma once

namespace dv::overlay {

// Hooks libEGL's eglSwapBuffers. Returns false when libEGL is not loaded yet;
// the caller retries.
bool install();
bool installed();

// 0 = idle (hook passes straight through), 1 = floating icon only,
// 2 = full menu. Levels below 2 also pace the render.
void set_level(int level);
int level();

// Disables the overlay UI and prevents it from reinitializing. The hook itself
// stays installed, so later swaps pass through to the original.
void shutdown();

}  // namespace dv::overlay
