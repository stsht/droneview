#include "droneview/line_backend.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"

#include "app/il2cpp/il2cpp_api.h"
#include "app/il2cpp/il2cpp_helpers.h"
#include "app/platform/platform.h"

// ESP "Line" feature. Borrowed from cpp_rebuild's FeatureRuntime entity walk,
// then adapted to draw one line from the local hero's feet to each enemy
// hero's feet, with a red endpoint dot.

namespace dv::line {
namespace {

constexpr const char* kTag = "droneview-line";
constexpr int kResolveRetryFrames = 60;
constexpr ImU32 kLineColor = IM_COL32(255, 255, 255, 235);
constexpr ImU32 kEnemyDotColor = IM_COL32(255, 48, 48, 255);
constexpr float kLineThickness = 2.0f;
constexpr float kEnemyDotRadius = 4.5f;

struct Vec3 {
    float x;
    float y;
    float z;
};

struct Snapshot {
    std::uint32_t id = 0;
    int camp = 0;
    bool dead = false;
    bool monster = false;
    bool has_foot = false;
    float foot_x = 0.0f;
    float foot_y = 0.0f;
    float foot_z = 0.0f;
    Vec3 foot_world{};
};

struct SnapshotResult {
    bool has_local_foot = false;
    float local_foot_x = 0.0f;
    float local_foot_y = 0.0f;
    float local_foot_z = 0.0f;
    Vec3 local_foot_world{};
    bool local_camp_known = false;
    int local_camp = 0;
    std::vector<Snapshot> entities;
};

std::mutex g_mutex;
bool g_resolved = false;
int g_retry = 0;
std::string g_status = "Line: waiting for IL2CPP";

app::il2cpp::FieldInfo* g_instance_field = nullptr;
app::il2cpp::FieldInfo* g_camera_field = nullptr;
std::size_t g_player_dict_offset = 0;
std::size_t g_monster_dict_offset = 0;
std::size_t g_local_player_offset = 0;
std::size_t g_id_offset = 0;
std::size_t g_camp_offset = 0;
std::size_t g_dead_offset = 0;
std::size_t g_position_offset = 0;
void* g_world_to_screen = nullptr;
void* g_foot_pos = nullptr;
void* g_entity_screen = nullptr;
void* g_screen_width = nullptr;
void* g_screen_height = nullptr;
int g_diag_frames = 0;

std::atomic<bool> g_line_enabled{false};

// IL2CPP expects calls from a registered thread. The render thread is not
// attached by Unity, so attach it before the first metadata/managed call.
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
    return true;
}

void* method_pointer(const app::il2cpp::MethodInfo* method) {
    if (method == nullptr) {
        return nullptr;
    }
    return *reinterpret_cast<void* const*>(method);
}

template <typename T>
T read_at(const void* base, std::size_t offset, T fallback = T{}) {
    if (base == nullptr) {
        return fallback;
    }
    T out{};
    std::memcpy(&out, static_cast<const std::uint8_t*>(base) + offset,
                sizeof(T));
    return out;
}

void* read_pointer_at(const void* base, std::size_t offset) {
    return read_at<void*>(base, offset, nullptr);
}

std::size_t field_offset_or_zero(app::il2cpp::Helpers& helpers,
                                 app::il2cpp::Class* klass, const char* name) {
    if (klass == nullptr) {
        return 0;
    }
    app::il2cpp::FieldInfo* field = helpers.find_field(klass, name);
    return field != nullptr ? helpers.field_offset(field) : 0;
}

app::il2cpp::Class* find_class_compat(app::il2cpp::Helpers& helpers,
                                      const char* image,
                                      const char* name_space,
                                      const char* name) {
    if (app::il2cpp::Class* klass =
            helpers.find_class(image, name_space, name)) {
        return klass;
    }
    return helpers.find_class_any_image(name_space, name);
}

bool resolve_locked() {
    auto& api = app::il2cpp::api();
    app::il2cpp::Helpers helpers(api);

    app::il2cpp::Class* battle_manager =
        find_class_compat(helpers, "Assembly-CSharp.dll", "", "BattleManager");
    app::il2cpp::Class* show_entity =
        find_class_compat(helpers, "Assembly-CSharp.dll", "", "ShowEntity");
    if (battle_manager == nullptr || show_entity == nullptr) {
        g_status = "Line: BattleManager/ShowEntity not found";
        return false;
    }

    app::il2cpp::FieldInfo* instance =
        helpers.find_field(battle_manager, "Instance");
    app::il2cpp::FieldInfo* player_dict =
        helpers.find_field(battle_manager, "m_dicPlayerShow");
    app::il2cpp::FieldInfo* monster_dict =
        helpers.find_field(battle_manager, "m_dicMonsterShow");
    if (instance == nullptr || player_dict == nullptr ||
        monster_dict == nullptr) {
        g_status = "Line: BattleManager fields not found";
        return false;
    }

    // Offsets below are the recovered live values from cpp_rebuild; the
    // dynamic lookup wins when the game exposes the field metadata.
    g_instance_field = instance;
    g_player_dict_offset = helpers.field_offset(player_dict);
    g_monster_dict_offset = helpers.field_offset(monster_dict);
    if (g_player_dict_offset == 0) {
        g_player_dict_offset = 0x60;
    }
    if (g_monster_dict_offset == 0) {
        g_monster_dict_offset = 0x68;
    }

    g_local_player_offset = 0;
    if (app::il2cpp::FieldInfo* local =
            helpers.find_field(battle_manager, "m_LocalPlayerShow")) {
        g_local_player_offset = helpers.field_offset(local);
    }
    if (g_local_player_offset == 0) {
        g_local_player_offset = 0x48;
    }

    g_id_offset = field_offset_or_zero(helpers, show_entity, "m_ID");
    g_camp_offset =
        field_offset_or_zero(helpers, show_entity, "m_EntityCampType");
    g_dead_offset = field_offset_or_zero(helpers, show_entity, "m_bDeath");
    g_position_offset =
        field_offset_or_zero(helpers, show_entity, "m_vCachePosition");
    if (g_id_offset == 0) {
        g_id_offset = 0x18c;
    }
    if (g_camp_offset == 0) {
        g_camp_offset = 0xd0;
    }
    if (g_dead_offset == 0) {
        g_dead_offset = 0xc5;
    }
    if (g_position_offset == 0) {
        g_position_offset = 0x28c;
    }

    if (const app::il2cpp::MethodInfo* method =
            helpers.find_method(show_entity, "Unity_EntityIconPos", 0)) {
        g_entity_screen = method_pointer(method);
    }
    if (const app::il2cpp::MethodInfo* method =
            helpers.find_method(show_entity, "GetFootPos", 0)) {
        g_foot_pos = method_pointer(method);
    }

    if (app::il2cpp::Class* game_method =
            find_class_compat(helpers, "Assembly-CSharp.dll", "", "GameMethod")) {
        if (app::il2cpp::FieldInfo* camera =
                helpers.find_field(game_method, "m_Camra")) {
            g_camera_field = camera;
        }
    }
    if (app::il2cpp::Class* camera_class = find_class_compat(
            helpers, "UnityEngine.CoreModule.dll", "UnityEngine", "Camera")) {
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(camera_class, "WorldToScreenPoint", 1)) {
            g_world_to_screen = method_pointer(method);
        }
    }
    if (app::il2cpp::Class* screen_class = find_class_compat(
            helpers, "UnityEngine.CoreModule.dll", "UnityEngine", "Screen")) {
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(screen_class, "get_width", 0)) {
            g_screen_width = method_pointer(method);
        }
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(screen_class, "get_height", 0)) {
            g_screen_height = method_pointer(method);
        }
    }

    g_resolved = true;
    g_status = "Line: Ready";
    app::platform::log_info(
        kTag,
        "Line bindings: Instance=%p playerDict=0x%zx monsterDict=0x%zx "
        "local=0x%zx id=0x%zx camp=0x%zx dead=0x%zx pos=0x%zx w2s=%p foot=%p "
        "icon=%p scrW=%p scrH=%p tid=%llu",
        static_cast<void*>(instance), g_player_dict_offset,
        g_monster_dict_offset, g_local_player_offset, g_id_offset,
        g_camp_offset, g_dead_offset, g_position_offset, g_world_to_screen,
        g_foot_pos, g_entity_screen, g_screen_width, g_screen_height,
        static_cast<unsigned long long>(app::platform::thread_id()));
    return true;
}

Vec3 project_to_screen(void* camera, const Vec3& world) {
    if (g_world_to_screen == nullptr || camera == nullptr) {
        return Vec3{};
    }
    using WorldFn = Vec3 (*)(void*, Vec3);
    return reinterpret_cast<WorldFn>(g_world_to_screen)(camera, world);
}

Vec3 entity_foot_world(const void* entity) {
    if (g_foot_pos != nullptr && entity != nullptr) {
        using FootFn = Vec3 (*)(void*);
        return reinterpret_cast<FootFn>(g_foot_pos)(
            const_cast<void*>(entity));
    }
    return read_at<Vec3>(entity, g_position_offset, Vec3{});
}

// Unity screen points use a bottom-left origin; ImGui uses top-left.
float flip_screen_y(float unity_y) {
    return ImGui::GetIO().DisplaySize.y - unity_y;
}

bool finite_vec3(const Vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
           std::isfinite(value.z);
}

// Camera.WorldToScreenPoint: z is the distance in front of the camera, so a
// non-positive z means the point is behind it and must not be drawn.
bool projected_valid(const Vec3& projected) {
    return finite_vec3(projected) && projected.z > 0.0f;
}

int read_screen_dimension(void* method) {
    if (method == nullptr) {
        return 0;
    }
    using Getter = int (*)();
    return reinterpret_cast<Getter>(method)();
}

SnapshotResult snapshot_locked() {
    SnapshotResult result;
    if (!g_resolved || g_instance_field == nullptr) {
        return result;
    }

    auto& api = app::il2cpp::api();
    app::il2cpp::Helpers helpers(api);

    void* battle_manager = nullptr;
    if (!helpers.get_static_field(g_instance_field, &battle_manager,
                                  sizeof(battle_manager)) ||
        battle_manager == nullptr) {
        return result;
    }

    void* camera = nullptr;
    if (g_camera_field != nullptr && g_world_to_screen != nullptr) {
        (void)helpers.get_static_field(g_camera_field, &camera, sizeof(camera));
    }
    const bool can_project = camera != nullptr && g_world_to_screen != nullptr;

    // Resolve the local hero's feet; the line starts here.
    void* local_player = read_pointer_at(battle_manager, g_local_player_offset);
    if (local_player != nullptr) {
        result.local_camp = read_at<int>(local_player, g_camp_offset, 0);
        result.local_camp_known = result.local_camp != 0;
        if (can_project) {
            const Vec3 foot = entity_foot_world(local_player);
            const Vec3 projected = project_to_screen(camera, foot);
            result.local_foot_world = foot;
            result.local_foot_z = projected.z;
            if (projected_valid(projected)) {
                result.local_foot_x = projected.x;
                result.local_foot_y = flip_screen_y(projected.y);
                result.has_local_foot = true;
            }
        } else if (g_entity_screen != nullptr) {
            using ScreenFn = Vec3 (*)(void*);
            const Vec3 screen =
                reinterpret_cast<ScreenFn>(g_entity_screen)(local_player);
            if (screen.x != 0.0f || screen.y != 0.0f) {
                result.local_foot_x = screen.x;
                result.local_foot_y = screen.y;
                result.has_local_foot = true;
            }
        }
    }

    std::set<std::uint32_t> seen_ids;
    const std::size_t dict_offsets[] = {g_player_dict_offset,
                                        g_monster_dict_offset};
    for (std::size_t dict_index = 0; dict_index < 2; ++dict_index) {
        void* dictionary = read_pointer_at(battle_manager, dict_offsets[dict_index]);
        if (dictionary == nullptr) {
            continue;
        }
        const int count = read_at<int>(dictionary, 0x20, 0);
        void* entries = read_pointer_at(dictionary, 0x18);
        if (count <= 0 || count > 4096 || entries == nullptr) {
            continue;
        }

        constexpr std::size_t kEntrySize = 0x18;
        constexpr std::size_t kEntryValue = 0x10;
        const auto* data = static_cast<const std::uint8_t*>(entries) + 0x20;
        for (int i = 0; i < count; ++i) {
            const std::uint8_t* entry =
                data + static_cast<std::size_t>(i) * kEntrySize;
            void* entity = read_at<void*>(entry, kEntryValue, nullptr);
            if (entity == nullptr) {
                continue;
            }
            // Dictionary entry layout on this Unity/IL2CPP build:
            //   +0x00 hash, +0x04 next, +0x08 key, +0x10 value.
            const std::uint32_t entity_id =
                read_at<std::uint32_t>(entity, g_id_offset, 0);
            const std::uint32_t dictionary_key = read_at<std::uint32_t>(entry, 0x8, 0);
            const std::uint32_t unique_id =
                dictionary_key != 0 ? dictionary_key : entity_id;
            if (unique_id != 0 && !seen_ids.insert(unique_id).second) {
                continue;
            }

            Snapshot snapshot;
            snapshot.id = unique_id;
            snapshot.camp = read_at<int>(entity, g_camp_offset, 0);
            snapshot.dead =
                read_at<std::uint8_t>(entity, g_dead_offset, 0) != 0;
            snapshot.monster = dict_index == 1;

            if (can_project) {
                const Vec3 foot = entity_foot_world(entity);
                const Vec3 projected = project_to_screen(camera, foot);
                snapshot.foot_world = foot;
                snapshot.foot_z = projected.z;
                if (projected_valid(projected)) {
                    snapshot.foot_x = projected.x;
                    snapshot.foot_y = flip_screen_y(projected.y);
                    snapshot.has_foot = true;
                }
            } else if (g_entity_screen != nullptr) {
                using ScreenFn = Vec3 (*)(void*);
                const Vec3 screen =
                    reinterpret_cast<ScreenFn>(g_entity_screen)(entity);
                if (screen.x != 0.0f || screen.y != 0.0f) {
                    snapshot.foot_x = screen.x;
                    snapshot.foot_y = screen.y;
                    snapshot.has_foot = true;
                }
            }
            result.entities.push_back(snapshot);
        }
    }
    return result;
}

}  // namespace

void shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_resolved = false;
    g_retry = 0;
    g_instance_field = nullptr;
    g_camera_field = nullptr;
    g_world_to_screen = nullptr;
    g_foot_pos = nullptr;
    g_entity_screen = nullptr;
    g_screen_width = nullptr;
    g_screen_height = nullptr;
    g_diag_frames = 0;
    g_status = "shutdown";
    g_line_enabled.store(false, std::memory_order_release);
}

bool ready() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_resolved;
}

std::string status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void set_line_enabled(bool enabled) {
    g_line_enabled.store(enabled, std::memory_order_release);
}

bool line_enabled() {
    return g_line_enabled.load(std::memory_order_acquire);
}

void render() {
    if (!g_line_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!app::il2cpp::api().ready()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status = "Line: waiting for IL2CPP bindings";
        return;
    }

    attach_current_thread();

    SnapshotResult snapshot;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_resolved) {
            if (g_retry > 0) {
                --g_retry;
            } else if (!resolve_locked()) {
                g_retry = kResolveRetryFrames;
            }
        }
        if (g_resolved) {
            snapshot = snapshot_locked();
        }
    }
    const ImVec2 display = ImGui::GetIO().DisplaySize;

    // Temporary diagnostics: ImGui surface size vs Unity Screen size and a
    // sample local/enemy projection. Logged on the first frame and then every
    // 120 frames while Line is enabled.
    const int screen_width = read_screen_dimension(g_screen_width);
    const int screen_height = read_screen_dimension(g_screen_height);
    if (g_diag_frames <= 0) {
        g_diag_frames = 120;
        const bool local_known = snapshot.local_camp_known;
        const int local_camp = snapshot.local_camp;
        const Snapshot* sample = nullptr;
        std::size_t enemy_count = 0;
        for (const Snapshot& candidate : snapshot.entities) {
            if (candidate.monster || candidate.dead) {
                continue;
            }
            if (local_known && candidate.camp == local_camp) {
                continue;
            }
            ++enemy_count;
            if (sample == nullptr) {
                sample = &candidate;
            }
        }
        if (sample == nullptr) {
            for (const Snapshot& candidate : snapshot.entities) {
                if (!candidate.monster && !candidate.dead) {
                    sample = &candidate;
                    break;
                }
            }
        }
        if (sample != nullptr) {
            const bool sample_offscreen =
                sample->foot_x < 0.0f || sample->foot_y < 0.0f ||
                sample->foot_x > display.x || sample->foot_y > display.y;
            app::platform::log_info(
                kTag,
                "diag display=%.1fx%.1f unityScreen=%dx%d localCamp=%d "
                "campKnown=%d localWorld=(%.2f,%.2f,%.2f) "
                "localProj=(%.1f,%.1f,%.2f) localValid=%d sampleId=%u "
                "camp=%d world=(%.2f,%.2f,%.2f) proj=(%.1f,%.1f,%.2f) "
                "valid=%d offscreen=%d enemies=%zu entities=%zu",
                display.x, display.y, screen_width, screen_height, local_camp,
                local_known ? 1 : 0, snapshot.local_foot_world.x,
                snapshot.local_foot_world.y, snapshot.local_foot_world.z,
                snapshot.local_foot_x, snapshot.local_foot_y,
                snapshot.local_foot_z, snapshot.has_local_foot ? 1 : 0,
                sample->id, sample->camp, sample->foot_world.x,
                sample->foot_world.y, sample->foot_world.z, sample->foot_x,
                sample->foot_y, sample->foot_z, sample->has_foot ? 1 : 0,
                sample_offscreen ? 1 : 0, enemy_count,
                snapshot.entities.size());
        } else {
            app::platform::log_info(
                kTag,
                "diag display=%.1fx%.1f unityScreen=%dx%d localCamp=%d "
                "campKnown=%d localWorld=(%.2f,%.2f,%.2f) "
                "localProj=(%.1f,%.1f,%.2f) localValid=%d enemies=%zu "
                "entities=%zu",
                display.x, display.y, screen_width, screen_height, local_camp,
                local_known ? 1 : 0, snapshot.local_foot_world.x,
                snapshot.local_foot_world.y, snapshot.local_foot_world.z,
                snapshot.local_foot_x, snapshot.local_foot_y,
                snapshot.local_foot_z, snapshot.has_local_foot ? 1 : 0,
                enemy_count, snapshot.entities.size());
        }
    } else {
        --g_diag_frames;
    }

    if (!snapshot.has_local_foot || snapshot.entities.empty()) {
        return;
    }

    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImVec2 local_point(snapshot.local_foot_x, snapshot.local_foot_y);

    for (const Snapshot& entity : snapshot.entities) {
        // Line is player-only: skip the monster/minion dictionary entries.
        if (entity.monster || entity.dead || entity.id == 0 ||
            !entity.has_foot) {
            continue;
        }
        // Only enemy heroes get a line + red endpoint.
        if (snapshot.local_camp_known) {
            if (entity.camp == snapshot.local_camp) {
                continue;
            }
        }
        const ImVec2 enemy_point(entity.foot_x, entity.foot_y);
        if (!std::isfinite(enemy_point.x) || !std::isfinite(enemy_point.y)) {
            continue;
        }
        // Draw even when the enemy is off-screen; ImGui clips the visible
        // portion to the viewport. Only reject absurd coordinates.
        if (std::fabs(enemy_point.x) > 1.0e6f ||
            std::fabs(enemy_point.y) > 1.0e6f) {
            continue;
        }
        const float dx = enemy_point.x - local_point.x;
        const float dy = enemy_point.y - local_point.y;
        if (dx * dx + dy * dy < 4.0f) {
            continue;
        }

        draw->AddLine(local_point, enemy_point, kLineColor, kLineThickness);
        draw->AddCircleFilled(enemy_point, kEnemyDotRadius, kEnemyDotColor);
    }
}

}  // namespace dv::line
