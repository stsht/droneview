#include "droneview/backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/core/symbol_resolver.h"
#include "app/core/target_symbols.h"
#include "app/elf/elf_module.h"
#include "app/il2cpp/il2cpp_api.h"
#include "app/il2cpp/il2cpp_helpers.h"
#include "app/platform/platform.h"
#include "initial_check.h"

namespace dv::backend {
namespace {

constexpr const char* kTag = "droneview";
const char* const kCandidates[] = {"liblogic.so", "libcsharp.so", "libfirst.so"};

// Worker cadence. State polling is cheap; the FOV write is only issued while
// a match is live, so the scoreboard never sees a managed call.
constexpr auto kStateInterval = std::chrono::milliseconds(250);
constexpr auto kApplyInterval = std::chrono::milliseconds(100);

std::mutex g_mutex;
std::atomic<bool> g_ready{false};
std::atomic<bool> g_initial_checks_passed{false};
std::atomic<bool> g_stop{false};
std::atomic<bool> g_in_battle{false};
std::atomic<std::uint32_t> g_match_epoch{0};
std::thread g_worker;
std::once_flag g_start_once;

std::string g_status = "Not Ready: checking MLBB version...";

app::il2cpp::FieldInfo* g_camera_field = nullptr;
app::il2cpp::FieldInfo* g_battle_instance_field = nullptr;
std::size_t g_local_player_offset = 0;
void* g_show_camera = nullptr;
void* g_get_fov = nullptr;
void* g_set_fov = nullptr;

// Desired state, written by the render thread.
std::atomic<bool> g_desired_enabled{false};
std::atomic<float> g_desired_fov{-1.0f};

// Worker-owned apply state.
float g_original_fov = 60.0f;
float g_last_applied = -1.0f;
bool g_have_original = false;
bool g_logged_enabled = false;

void set_status(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_status = text;
}

void* method_pointer(const app::il2cpp::MethodInfo* method) {
    return method != nullptr ? *reinterpret_cast<void* const*>(method) : nullptr;
}

void* read_ptr(const void* base, std::size_t offset) {
    if (base == nullptr || offset == 0) {
        return nullptr;
    }
    void* out = nullptr;
    std::memcpy(&out, static_cast<const std::uint8_t*>(base) + offset,
                sizeof(out));
    return out;
}

thread_local void* t_il2cpp_thread = nullptr;
thread_local bool t_attach_warned = false;

bool attach_current_thread() {
    if (t_il2cpp_thread != nullptr) {
        return true;
    }
    auto& api = app::il2cpp::api();
    if (api.thread_attach == nullptr || api.domain_get == nullptr) {
        if (!t_attach_warned) {
            app::platform::log_error(
                kTag,
                "il2cpp_thread_attach unavailable; continuing unattached (tid=%llu)",
                static_cast<unsigned long long>(app::platform::thread_id()));
            t_attach_warned = true;
        }
        return false;
    }
    app::il2cpp::Domain* domain = api.domain_get();
    if (domain == nullptr) {
        return false;
    }
    void* thread = api.thread_attach(domain);
    if (thread == nullptr) {
        return false;
    }
    t_il2cpp_thread = thread;
    app::platform::log_info(kTag, "il2cpp thread attached (tid=%llu thread=%p)",
                            static_cast<unsigned long long>(app::platform::thread_id()),
                            thread);
    return true;
}

void detach_current_thread() {
    if (t_il2cpp_thread == nullptr) {
        return;
    }
    auto& api = app::il2cpp::api();
    if (api.thread_detach != nullptr) {
        api.thread_detach(t_il2cpp_thread);
    }
    t_il2cpp_thread = nullptr;
}

int expected_unique_symbols() {
    static const int value = [] {
        std::vector<std::string> names = app::core::target_symbol_names();
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        return static_cast<int>(names.size());
    }();
    return value;
}

int expected_optional_symbols() {
    static const int value = [] {
        std::vector<std::string> names = app::core::optional_target_symbol_names();
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        return static_cast<int>(names.size());
    }();
    return value;
}

app::il2cpp::Class* find_class_compat(app::il2cpp::Helpers& helpers,
                                      const char* image,
                                      const char* name_space,
                                      const char* name) {
    if (app::il2cpp::Class* klass = helpers.find_class(image, name_space, name)) {
        return klass;
    }
    return helpers.find_class_any_image(name_space, name);
}

bool resolve_once(int attempt) {
    app::core::TargetSymbolTable merged;
    app::core::TargetSymbolTable optional;
    const std::vector<std::string> names = app::core::target_symbol_names();
    const std::vector<std::string> optional_names =
        app::core::optional_target_symbol_names();
    const int expected = expected_unique_symbols();
    const int optional_expected = expected_optional_symbols();
    bool saw_library = false;

    for (const char* candidate : kCandidates) {
        if (app::platform::module_base(candidate) == 0) {
            continue;
        }
        saw_library = true;
        app::elf::ElfModule module;
        if (!module.open(candidate)) {
            continue;
        }
        app::core::SymbolResolver resolver(module);
        for (const auto& symbol : resolver.resolve_all(names)) {
            if (merged.get(symbol.name) == 0) {
                merged.set(symbol.name, symbol.address);
            }
        }
        for (const auto& symbol : resolver.resolve_all(optional_names)) {
            if (optional.get(symbol.name) == 0) {
                optional.set(symbol.name, symbol.address);
            }
        }
        app::platform::log_info(
            kTag, "IL2CPP from %s: merged %zu/%d (+%zu/%d optional) tid=%llu",
            candidate, merged.size(), expected, optional.size(), optional_expected,
            static_cast<unsigned long long>(app::platform::thread_id()));
        if (static_cast<int>(merged.size()) >= expected &&
            static_cast<int>(optional.size()) >= optional_expected) {
            break;
        }
    }

    if (!saw_library) {
        set_status("waiting for liblogic.so / libcsharp.so");
        return false;
    }
    if (static_cast<int>(merged.size()) < expected || !app::il2cpp::api().bind(merged)) {
        app::il2cpp::api().reset();
        set_status("IL2CPP incomplete (" + std::to_string(merged.size()) + "/" +
                   std::to_string(expected) + ")");
        return false;
    }
    app::il2cpp::api().bind_optional(optional);
    app::platform::log_info(kTag, "IL2CPP thread attach: %s (tid=%llu)",
                            app::il2cpp::api().thread_attach != nullptr
                                ? "available"
                                : "missing",
                            static_cast<unsigned long long>(
                                app::platform::thread_id()));
    attach_current_thread();

    app::il2cpp::Helpers helpers(app::il2cpp::api());

    const app::il2cpp::Image* assembly_image =
        helpers.find_image("Assembly-CSharp.dll");
    if (assembly_image == nullptr) {
        set_status("waiting for Assembly-CSharp.dll");
        app::platform::log_info(
            kTag, "attempt %d: Assembly-CSharp.dll not loaded yet (tid=%llu)",
            attempt, static_cast<unsigned long long>(app::platform::thread_id()));
        return false;
    }
    app::il2cpp::Class* game_method =
        app::il2cpp::api().class_from_name(assembly_image, "", "GameMethod");
    if (game_method == nullptr) {
        set_status("GameMethod not found");
        return false;
    }

    app::il2cpp::FieldInfo* camera_field = helpers.find_field(game_method, "m_Camra");
    void* show_camera = method_pointer(helpers.find_method(game_method, "ShowCamera", 0));

    app::il2cpp::Class* camera_class =
        helpers.find_class("UnityEngine.CoreModule.dll", "UnityEngine", "Camera");
    if (camera_class == nullptr) {
        camera_class = helpers.find_class_any_image("UnityEngine", "Camera");
    }
    if (camera_class == nullptr) {
        set_status("UnityEngine.Camera not found");
        return false;
    }
    void* set_fov = method_pointer(helpers.find_method(camera_class, "set_fieldOfView", 1));
    void* get_fov = method_pointer(helpers.find_method(camera_class, "get_fieldOfView", 0));

    if (camera_field == nullptr || set_fov == nullptr) {
        set_status("camera bindings missing (m_Camra / set_fieldOfView)");
        return false;
    }

    // Battle state source. Used to keep the render thread out of IL2CPP once
    // the match is over.
    app::il2cpp::Class* battle_manager =
        find_class_compat(helpers, "Assembly-CSharp.dll", "", "BattleManager");
    app::il2cpp::FieldInfo* instance_field =
        battle_manager != nullptr ? helpers.find_field(battle_manager, "Instance") : nullptr;
    std::size_t local_offset = 0;
    if (battle_manager != nullptr) {
        if (app::il2cpp::FieldInfo* local =
                helpers.find_field(battle_manager, "m_LocalPlayerShow")) {
            local_offset = helpers.field_offset(local);
        }
    }
    if (local_offset == 0) {
        local_offset = 0x48;
    }
    if (instance_field == nullptr) {
        app::platform::log_error(kTag, "BattleManager.Instance missing; battle gate disabled");
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_camera_field = camera_field;
        g_battle_instance_field = instance_field;
        g_local_player_offset = local_offset;
        g_show_camera = show_camera;
        g_get_fov = get_fov;
        g_set_fov = set_fov;
        g_status = "Ready!";
        g_ready.store(true, std::memory_order_release);
    }
    app::platform::log_info(kTag, "ready: m_Camra=%p setFov=%p tid=%llu",
                            static_cast<void*>(camera_field), set_fov,
                            static_cast<unsigned long long>(app::platform::thread_id()));
    return true;
}

// True only when a match is genuinely live. Both checks are plain pointer
// reads, so this is safe to poll while the scene is being torn down.
bool poll_battle_locked() {
    if (g_battle_instance_field == nullptr) {
        return true;
    }
    app::il2cpp::Helpers helpers(app::il2cpp::api());
    void* manager = nullptr;
    if (!helpers.get_static_field(g_battle_instance_field, &manager,
                                  sizeof(manager)) ||
        manager == nullptr) {
        return false;
    }
    return read_ptr(manager, g_local_player_offset) != nullptr;
}

void restore_fov_locked(void* camera) {
    if (!g_have_original || g_set_fov == nullptr || camera == nullptr) {
        g_have_original = false;
        g_last_applied = -1.0f;
        return;
    }
    reinterpret_cast<void (*)(void*, float)>(g_set_fov)(camera, g_original_fov);
    app::platform::log_info(kTag, "drone disabled, FOV restored to %.2f", g_original_fov);
    g_have_original = false;
    g_last_applied = -1.0f;
    g_logged_enabled = false;
}

void apply_pending() {
    const bool enabled = g_desired_enabled.load(std::memory_order_acquire);
    const float want = g_desired_fov.load(std::memory_order_acquire);

    app::il2cpp::Helpers helpers(app::il2cpp::api());
    void* camera = nullptr;
    if (g_camera_field != nullptr) {
        (void)helpers.get_static_field(g_camera_field, &camera, sizeof(camera));
    }
    if (camera == nullptr) {
        return;
    }

    if (!enabled) {
        restore_fov_locked(camera);
        return;
    }

    if (!g_have_original && g_get_fov != nullptr) {
        g_original_fov =
            reinterpret_cast<float (*)(void*)>(g_get_fov)(camera);
        g_have_original = true;
        if (g_show_camera != nullptr) {
            reinterpret_cast<void (*)()>(g_show_camera)();
        }
        app::platform::log_info(kTag, "drone enabled, original FOV %.2f", g_original_fov);
    }
    if (want <= 0.0f) {
        return;
    }
    const float target = std::max(20.0f, std::min(120.0f, want));
    if (g_last_applied > 0.0f && std::fabs(target - g_last_applied) < 0.01f) {
        return;
    }
    reinterpret_cast<void (*)(void*, float)>(g_set_fov)(camera, target);
    g_last_applied = target;
    if (!g_logged_enabled) {
        app::platform::log_info(kTag, "applying FOV %.2f", target);
        g_logged_enabled = true;
    }
}

void monitor_loop() {
    auto next_state = std::chrono::steady_clock::now();
    auto next_apply = next_state;
    bool was_battle = false;
    while (!g_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const auto now = std::chrono::steady_clock::now();
        if (now < next_state) {
            continue;
        }
        next_state = now + kStateInterval;

        attach_current_thread();

        bool battle = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            battle = poll_battle_locked();
        }
        if (was_battle && !battle) {
            g_match_epoch.fetch_add(1, std::memory_order_release);
            app::platform::log_info(kTag, "match ended; FOV work suspended");
        }
        was_battle = battle;
        g_in_battle.store(battle, std::memory_order_release);

        // The scoreboard destroys the battle scene: touching the camera there
        // is what froze the app. Stay out until a new match is live.
        if (!battle) {
            continue;
        }
        if (now < next_apply) {
            continue;
        }
        next_apply = now + kApplyInterval;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            apply_pending();
        }
    }
    detach_current_thread();
}

void worker_main() {
    bool checks_passed = false;
    while (!g_stop.load(std::memory_order_acquire)) {
        const dv::initial_check::Result check = dv::initial_check::run();
        switch (check.status) {
            case dv::initial_check::Status::VersionPending:
                set_status("Not Ready: checking MLBB version...");
                break;
            case dv::initial_check::Status::VersionUnsupported:
                g_initial_checks_passed.store(false, std::memory_order_release);
                set_status(dv::initial_check::unsupported_version_status(check.version));
                app::platform::log_error(
                    kTag, "unsupported MLBB version '%s' (expected 2.2.23 or 2.2.16)",
                    check.version.c_str());
                return;
            case dv::initial_check::Status::GameLibraryMissing:
                g_initial_checks_passed.store(false, std::memory_order_release);
                set_status("Not Ready! game lib is not loaded");
                break;
            case dv::initial_check::Status::Passed:
                g_initial_checks_passed.store(true, std::memory_order_release);
                set_status("waiting for IL2CPP bindings");
                app::platform::log_info(kTag, "initial checks passed: MLBB '%s'",
                                        check.version.c_str());
                checks_passed = true;
                break;
        }
        if (checks_passed) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    if (g_stop.load(std::memory_order_acquire)) {
        return;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(3000));

    int attempt = 0;
    while (!g_stop.load(std::memory_order_acquire)) {
        ++attempt;
        app::platform::log_info(kTag, "resolve attempt %d (tid=%llu)", attempt,
                                static_cast<unsigned long long>(
                                    app::platform::thread_id()));
        if (resolve_once(attempt)) {
            monitor_loop();
            return;
        }
        detach_current_thread();
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
    }
    detach_current_thread();
}

}  // namespace

void initialize() {
    std::call_once(g_start_once, [] {
        g_stop.store(false, std::memory_order_release);
        try {
            g_worker = std::thread(worker_main);
        } catch (...) {
            app::platform::log_error(kTag, "failed to start resolution worker");
        }
    });
}

void shutdown() {
    g_stop.store(true, std::memory_order_release);
    if (g_worker.joinable()) {
        g_worker.join();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_ready.store(false, std::memory_order_release);
    g_initial_checks_passed.store(false, std::memory_order_release);
    g_in_battle.store(false, std::memory_order_release);
    g_camera_field = nullptr;
    g_battle_instance_field = nullptr;
    g_local_player_offset = 0;
    g_show_camera = nullptr;
    g_get_fov = nullptr;
    g_set_fov = nullptr;
    g_have_original = false;
    g_last_applied = -1.0f;
    g_logged_enabled = false;
    g_desired_enabled.store(false, std::memory_order_release);
    g_desired_fov.store(-1.0f, std::memory_order_release);
    g_status = "shutdown";
}

bool ready() {
    return g_ready.load(std::memory_order_acquire);
}

bool initial_checks_passed() {
    return g_initial_checks_passed.load(std::memory_order_acquire);
}

bool in_battle() {
    return g_in_battle.load(std::memory_order_acquire);
}

std::uint32_t match_epoch() {
    return g_match_epoch.load(std::memory_order_acquire);
}

std::string status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void apply(bool enabled, float fov) {
    g_desired_enabled.store(enabled, std::memory_order_release);
    g_desired_fov.store(fov, std::memory_order_release);
}

}  // namespace dv::backend
