#include "overlay_hook.h"

#include <atomic>
#include <mutex>
#include <thread>

#include "app/elf/elf_module.h"
#include "app/hooks/hook_engine.h"
#include "app/platform/platform.h"
#include "droneview/frontend.h"
#include "runtime.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>

namespace dv::overlay {
namespace {

std::mutex g_install_mutex;
std::mutex g_ui_mutex;
bool g_installed = false;
bool g_failure_logged = false;

using EglSwapBuffersFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
std::atomic<EglSwapBuffersFn> g_original_swap{nullptr};
std::atomic<bool> g_original_wait_logged{false};
std::atomic<bool> g_ui_ready{false};
std::atomic<bool> g_disabled{false};
std::atomic<int> g_ui_retry_frames{0};
std::atomic<int> g_level{0};
EGLContext g_ui_context = EGL_NO_CONTEXT;

// Swap counter, used for frame pacing. The first kWarmupSwaps swaps are drawn
// one frame in eight so a cold launch keeps its baseline cost, then the icon
// settles at ~40 Hz and the expanded menu draws every frame.
constexpr unsigned kWarmupSwaps = 360;
std::atomic<unsigned> g_swap_seq{0};

// Surface size is queried only when the surface handle changes or every
// kResizeRefresh rendered frames.
constexpr unsigned kResizeRefresh = 90;
EGLSurface g_cached_surface = EGL_NO_SURFACE;
EGLint g_cached_w = 0;
EGLint g_cached_h = 0;
unsigned g_resize_tick = 0;

unsigned frame_stride(unsigned seq, int level) {
    if (seq < kWarmupSwaps) {
        return 8u;
    }
    if (level >= 2 || dv::frontend::menu_expanded()) {
        return 1u;
    }
    return 3u;
}

void update_surface_size(EGLDisplay display, EGLSurface surface) {
    const bool surface_changed = surface != g_cached_surface;
    const bool refresh = (++g_resize_tick % kResizeRefresh) == 0u;
    if (!surface_changed && !refresh) {
        if (g_cached_w > 0 && g_cached_h > 0) {
            dv::frontend::set_display_size(g_cached_w, g_cached_h);
        }
        return;
    }
    EGLint width = 0;
    EGLint height = 0;
    if (eglQuerySurface(display, surface, EGL_WIDTH, &width) != EGL_TRUE ||
        eglQuerySurface(display, surface, EGL_HEIGHT, &height) != EGL_TRUE ||
        width <= 0 || height <= 0) {
        return;
    }
    g_cached_surface = surface;
    g_cached_w = width;
    g_cached_h = height;
    dv::frontend::set_display_size(width, height);
}

void ensure_ui_locked() {
    if (g_disabled.load(std::memory_order_acquire)) {
        return;
    }

    const EGLContext context = eglGetCurrentContext();
    if (context == EGL_NO_CONTEXT) {
        g_ui_retry_frames.store(120, std::memory_order_relaxed);
        return;
    }
    if (eglGetCurrentSurface(EGL_DRAW) == EGL_NO_SURFACE) {
        g_ui_retry_frames.store(120, std::memory_order_relaxed);
        return;
    }

    if (g_ui_ready.load(std::memory_order_acquire)) {
        if (g_ui_context == context) {
            return;
        }
        g_ui_ready.store(false, std::memory_order_release);
        g_ui_retry_frames.store(0, std::memory_order_relaxed);
        dv::frontend::reset_for_context_loss();
        app::platform::log_info("droneview", "overlay: EGL context changed; reinitializing");
    }

    if (g_ui_retry_frames.load(std::memory_order_relaxed) > 0) {
        g_ui_retry_frames.fetch_sub(1, std::memory_order_relaxed);
        return;
    }

    if (dv::runtime::ensure_ui()) {
        g_ui_context = context;
        g_ui_ready.store(true, std::memory_order_release);
        app::platform::log_info("droneview", "overlay UI ready");
    } else {
        g_ui_retry_frames.store(120, std::memory_order_relaxed);
    }
}

EGLBoolean overlay_swap(EGLDisplay display, EGLSurface surface) {
    EglSwapBuffersFn original = g_original_swap.load(std::memory_order_acquire);
    if (original == nullptr) {
        for (int i = 0; i < 4096 && original == nullptr; ++i) {
            std::this_thread::yield();
            original = g_original_swap.load(std::memory_order_acquire);
        }
        if (original == nullptr) {
            if (!g_original_wait_logged.exchange(true, std::memory_order_acq_rel)) {
                app::platform::log_error("droneview",
                                         "overlay: original eglSwapBuffers not published");
            }
            return EGL_FALSE;
        }
        g_original_wait_logged.store(false, std::memory_order_release);
    }

    const int level = g_level.load(std::memory_order_relaxed);
    if (level <= 0 || g_disabled.load(std::memory_order_relaxed)) {
        return original(display, surface);
    }

    const unsigned seq = g_swap_seq.fetch_add(1, std::memory_order_relaxed);
    const unsigned stride = frame_stride(seq, level);
    if (stride > 1u && (seq % stride) != 0u) {
        return original(display, surface);
    }

    {
        std::lock_guard<std::mutex> lock(g_ui_mutex);
        if (!g_disabled.load(std::memory_order_acquire)) {
            ensure_ui_locked();
            const EGLContext current = eglGetCurrentContext();
            if (g_ui_ready.load(std::memory_order_acquire) &&
                dv::runtime::ui_ready() && current != EGL_NO_CONTEXT &&
                current == g_ui_context) {
                update_surface_size(display, surface);
                dv::runtime::frame();
            }
        }
    }
    return original(display, surface);
}

}  // namespace

bool install() {
    std::lock_guard<std::mutex> lock(g_install_mutex);
    if (g_installed) {
        return true;
    }
    app::elf::ElfModule egl;
    if (!egl.open("libEGL.so")) {
        if (!g_failure_logged) {
            app::platform::log_error("droneview", "overlay: libEGL.so not loaded");
            g_failure_logged = true;
        }
        return false;
    }
    const app::uptr address = egl.symbol("eglSwapBuffers");
    if (address == 0) {
        if (!g_failure_logged) {
            app::platform::log_error("droneview", "overlay: eglSwapBuffers not found");
            g_failure_logged = true;
        }
        return false;
    }

    app::hooks::HookEngine engine;
    const app::hooks::HookResult result = engine.install(
        reinterpret_cast<void*>(address), reinterpret_cast<void*>(&overlay_swap));
    if (!result.ok || result.original == nullptr) {
        if (!g_failure_logged) {
            app::platform::log_error("droneview", "overlay hook failed: %s",
                                     result.error.c_str());
            g_failure_logged = true;
        }
        return false;
    }
    g_original_swap.store(reinterpret_cast<EglSwapBuffersFn>(result.original),
                          std::memory_order_release);
    g_installed = true;
    g_failure_logged = false;
    app::platform::log_info("droneview", "overlay hook installed: eglSwapBuffers @ 0x%lx",
                            static_cast<unsigned long>(address));
    return true;
}

bool installed() {
    std::lock_guard<std::mutex> lock(g_install_mutex);
    return g_installed;
}

void set_level(int level) {
    if (level < 0) level = 0;
    if (level > 2) level = 2;
    g_level.store(level, std::memory_order_release);
}

int level() {
    return g_level.load(std::memory_order_acquire);
}

void shutdown() {
    std::lock_guard<std::mutex> lock(g_ui_mutex);
    g_disabled.store(true, std::memory_order_release);
    g_ui_ready.store(false, std::memory_order_release);
    g_ui_retry_frames.store(0, std::memory_order_relaxed);
    g_ui_context = EGL_NO_CONTEXT;
    g_cached_surface = EGL_NO_SURFACE;
    g_cached_w = 0;
    g_cached_h = 0;
    g_level.store(0, std::memory_order_release);
}

}  // namespace dv::overlay
