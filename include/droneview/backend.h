#pragma once

#include <cstdint>
#include <string>

namespace dv::backend {

// Starts the resolution worker. Safe to call once; never blocks.
void initialize();

// Stops the worker and releases bindings.
void shutdown();

// True when liblogic/libcsharp were found, IL2CPP was bound, and the camera
// field/methods were resolved.
bool ready();

// True only after the initial checks passed: MLBB is v2.2.23 or v2.2.16 and at
// least one native game library (libfirst/libcsharp/liblogic) is loaded.
bool initial_checks_passed();

// True while a live match is running (BattleManager.Instance and the local
// player are both non-null). Refreshed by the worker at ~4 Hz.
bool in_battle();

// Increments every time in_battle() goes true -> false.
std::uint32_t match_epoch();

// Human readable resolution state (safe to call from the render thread).
std::string status();

// Records the desired drone state. Cheap atomic stores; the worker does the
// IL2CPP work off the GL thread. A non-positive fov means no preset selected.
void apply(bool enabled, float fov);

}  // namespace dv::backend
