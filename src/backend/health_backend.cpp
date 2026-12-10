#include "droneview/health_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"

#include "app/il2cpp/il2cpp_api.h"
#include "app/il2cpp/il2cpp_helpers.h"
#include "app/platform/platform.h"

// ESP "Health" feature. Borrowed from cpp_rebuild's Show Object "Health"
// feature: read ShowEntity.m_Hp / m_HpMax and draw a ratio bar above the
// enemy's head. The bar uses the enemy red color from esp_health.jpg.

namespace dv::health {
namespace {

constexpr const char* kTag = "droneview-health";
constexpr int kResolveRetryFrames = 60;
constexpr float kOffscreenMargin = 128.0f;
constexpr float kLowHpShowRatio = 0.5f;  // show at 50% HP or below

struct Vec3 {
    float x;
    float y;
    float z;
};

struct Snapshot {
    std::uint32_t id = 0;
    int camp = 0;
    bool dead = false;
    bool has_head = false;
    bool has_foot = false;
    float head_x = 0.0f;
    float head_y = 0.0f;
    float foot_x = 0.0f;
    float foot_y = 0.0f;
    std::int32_t hp = 0;
    std::int32_t hp_max = 0;
    std::string role_name;
};

struct SnapshotResult {
    bool local_camp_known = false;
    int local_camp = 0;
    std::vector<Snapshot> entities;
};

std::mutex g_mutex;
bool g_resolved = false;
int g_retry = 0;
std::string g_status = "Health: waiting for IL2CPP";
int g_diag_logs = 0;

app::il2cpp::FieldInfo* g_instance_field = nullptr;
app::il2cpp::FieldInfo* g_camera_field = nullptr;
std::size_t g_player_dict_offset = 0;
std::size_t g_local_player_offset = 0;
std::size_t g_id_offset = 0;
std::size_t g_camp_offset = 0;
std::size_t g_dead_offset = 0;
std::size_t g_position_offset = 0;
std::size_t g_hp_offset = 0;
std::size_t g_hp_max_offset = 0;
std::size_t g_role_name_offset = 0;
void* g_world_to_screen = nullptr;
void* g_head_pos = nullptr;
void* g_foot_pos = nullptr;
void* g_entity_screen = nullptr;

std::atomic<bool> g_health_enabled{false};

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

std::string read_string(app::il2cpp::Helpers& helpers, const void* entity,
                        std::size_t offset) {
    if (offset == 0) {
        return std::string();
    }
    void* text = read_pointer_at(entity, offset);
    if (text == nullptr) {
        return std::string();
    }
    return helpers.string_to_utf8(reinterpret_cast<app::il2cpp::String*>(text));
}

bool resolve_locked() {
    auto& api = app::il2cpp::api();
    app::il2cpp::Helpers helpers(api);

    app::il2cpp::Class* battle_manager =
        find_class_compat(helpers, "Assembly-CSharp.dll", "", "BattleManager");
    app::il2cpp::Class* show_entity =
        find_class_compat(helpers, "Assembly-CSharp.dll", "", "ShowEntity");
    if (battle_manager == nullptr || show_entity == nullptr) {
        g_status = "Health: BattleManager/ShowEntity not found";
        return false;
    }

    app::il2cpp::FieldInfo* instance =
        helpers.find_field(battle_manager, "Instance");
    app::il2cpp::FieldInfo* player_dict =
        helpers.find_field(battle_manager, "m_dicPlayerShow");
    if (instance == nullptr || player_dict == nullptr) {
        g_status = "Health: BattleManager fields not found";
        return false;
    }

    // Offsets below are the recovered live values from cpp_rebuild; the
    // dynamic lookup wins when the game exposes the field metadata.
    g_instance_field = instance;
    g_player_dict_offset = helpers.field_offset(player_dict);
    if (g_player_dict_offset == 0) {
        g_player_dict_offset = 0x60;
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
    g_hp_offset = field_offset_or_zero(helpers, show_entity, "m_Hp");
    g_hp_max_offset = field_offset_or_zero(helpers, show_entity, "m_HpMax");
    g_role_name_offset =
        field_offset_or_zero(helpers, show_entity, "m_RoleName");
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
    if (g_hp_offset == 0) {
        g_hp_offset = 0x1a4;
    }
    if (g_hp_max_offset == 0) {
        g_hp_max_offset = 0x1a8;
    }
    if (g_role_name_offset == 0) {
        g_role_name_offset = 0x460;
    }

    if (const app::il2cpp::MethodInfo* method =
            helpers.find_method(show_entity, "Unity_EntityIconPos", 0)) {
        g_entity_screen = method_pointer(method);
    }
    if (const app::il2cpp::MethodInfo* method =
            helpers.find_method(show_entity, "GetHeadPos", 0)) {
        g_head_pos = method_pointer(method);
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

    g_resolved = true;
    g_status = "Health: Ready";
    app::platform::log_info(
        kTag,
        "Health bindings: playerDict=0x%zx local=0x%zx id=0x%zx camp=0x%zx "
        "dead=0x%zx pos=0x%zx hp=0x%zx hpMax=0x%zx role=0x%zx w2s=%p "
        "head=%p foot=%p icon=%p tid=%llu",
        g_player_dict_offset, g_local_player_offset, g_id_offset,
        g_camp_offset, g_dead_offset, g_position_offset, g_hp_offset,
        g_hp_max_offset, g_role_name_offset, g_world_to_screen, g_head_pos,
        g_foot_pos, g_entity_screen,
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

Vec3 entity_head_world(const void* entity) {
    if (g_head_pos != nullptr && entity != nullptr) {
        using PosFn = Vec3 (*)(void*);
        return reinterpret_cast<PosFn>(g_head_pos)(const_cast<void*>(entity));
    }
    return read_at<Vec3>(entity, g_position_offset, Vec3{});
}

Vec3 entity_foot_world(const void* entity) {
    if (g_foot_pos != nullptr && entity != nullptr) {
        using PosFn = Vec3 (*)(void*);
        return reinterpret_cast<PosFn>(g_foot_pos)(const_cast<void*>(entity));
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

    // Resolve the local hero's camp so teammates can be skipped.
    void* local_player = read_pointer_at(battle_manager, g_local_player_offset);
    if (local_player != nullptr) {
        result.local_camp = read_at<int>(local_player, g_camp_offset, 0);
        result.local_camp_known = result.local_camp != 0;
    }

    std::set<std::uint32_t> seen_ids;
    void* dictionary = read_pointer_at(battle_manager, g_player_dict_offset);
    if (dictionary == nullptr) {
        return result;
    }
    const int count = read_at<int>(dictionary, 0x20, 0);
    void* entries = read_pointer_at(dictionary, 0x18);
    if (count <= 0 || count > 4096 || entries == nullptr) {
        return result;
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
        snapshot.dead = read_at<std::uint8_t>(entity, g_dead_offset, 0) != 0;
        snapshot.hp = read_at<std::int32_t>(entity, g_hp_offset, 0);
        snapshot.hp_max = read_at<std::int32_t>(entity, g_hp_max_offset, 0);
        snapshot.role_name =
            read_string(helpers, entity, g_role_name_offset);

        if (can_project) {
            const Vec3 head = entity_head_world(entity);
            const Vec3 head_projected = project_to_screen(camera, head);
            if (projected_valid(head_projected)) {
                snapshot.head_x = head_projected.x;
                snapshot.head_y = flip_screen_y(head_projected.y);
                snapshot.has_head = true;
            }
            const Vec3 foot = entity_foot_world(entity);
            const Vec3 foot_projected = project_to_screen(camera, foot);
            if (projected_valid(foot_projected)) {
                snapshot.foot_x = foot_projected.x;
                snapshot.foot_y = flip_screen_y(foot_projected.y);
                snapshot.has_foot = true;
            }
        } else if (g_entity_screen != nullptr) {
            using ScreenFn = Vec3 (*)(void*);
            const Vec3 screen =
                reinterpret_cast<ScreenFn>(g_entity_screen)(entity);
            if (screen.x != 0.0f || screen.y != 0.0f) {
                snapshot.head_x = screen.x;
                snapshot.head_y = screen.y;
                snapshot.foot_x = screen.x;
                snapshot.foot_y = screen.y + 48.0f;
                snapshot.has_head = true;
                snapshot.has_foot = true;
            }
        }
        result.entities.push_back(std::move(snapshot));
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
    g_head_pos = nullptr;
    g_foot_pos = nullptr;
    g_entity_screen = nullptr;
    g_status = "shutdown";
    g_diag_logs = 0;
    g_health_enabled.store(false, std::memory_order_release);
}

bool ready() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_resolved;
}

std::string status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void set_health_enabled(bool enabled) {
    g_health_enabled.store(enabled, std::memory_order_release);
}

bool health_enabled() {
    return g_health_enabled.load(std::memory_order_acquire);
}

void render() {
    if (!g_health_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!app::il2cpp::api().ready()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status = "Health: waiting for IL2CPP bindings";
        return;
    }

    if (!attach_current_thread()) {
        return;
    }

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
    if (snapshot.entities.empty()) {
        return;
    }

    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;

    for (const Snapshot& entity : snapshot.entities) {
        if (entity.dead || entity.id == 0 || !entity.has_head) {
            continue;
        }
        // Enemy heroes only.
        if (snapshot.local_camp_known &&
            entity.camp == snapshot.local_camp) {
            continue;
        }
        if (entity.hp_max <= 0) {
            continue;
        }
        const float ratio = std::max(
            0.0f, std::min(1.0f, static_cast<float>(entity.hp) /
                                      static_cast<float>(entity.hp_max)));
        if (ratio > kLowHpShowRatio) {
            continue;  // above 50% HP -> no bar
        }
        if (!std::isfinite(entity.head_x) || !std::isfinite(entity.head_y)) {
            continue;
        }
        if (!entity.has_foot || !std::isfinite(entity.foot_x) ||
            !std::isfinite(entity.foot_y)) {
            continue;
        }
        if (entity.head_x < -kOffscreenMargin ||
            entity.head_y < -kOffscreenMargin ||
            entity.head_x > display.x + kOffscreenMargin ||
            entity.head_y > display.y + kOffscreenMargin) {
            continue;
        }

        float height = entity.foot_y - entity.head_y;
        if (!std::isfinite(height) || height <= 2.0f) {
            height = 48.0f;
        }
        // Sit just below the feet, starting at the Hero icon's right edge; the
        // 48 px Hero icon itself now renders below the feet.
        constexpr float kPortraitRadius = 24.0f;
        constexpr float kPortraitGap = 6.0f;
        const float width =
            std::max(120.0f, std::min(260.0f, height * 0.9f));
        const float bar_h =
            std::max(9.0f, std::min(16.0f, height * 0.07f));
        const float left = entity.foot_x + kPortraitRadius + kPortraitGap;
        const float right = left + width;
        const float top = entity.foot_y + 4.0f;
        const float bottom = top + bar_h;

        if (g_diag_logs < 8) {
            ++g_diag_logs;
            app::platform::log_info(
                "droneview",
                "health: name='%s' hp=%d/%d ratio=%.2f head=(%.1f,%.1f) "
                "foot=(%.1f,%.1f)",
                entity.role_name.c_str(), entity.hp, entity.hp_max, ratio,
                entity.head_x, entity.head_y, entity.foot_x, entity.foot_y);
        }

        draw->AddRectFilled(ImVec2(left, top), ImVec2(right, bottom),
                            IM_COL32(10, 10, 12, 210));
        draw->AddRectFilled(ImVec2(left, top),
                            ImVec2(left + width * ratio, bottom),
                            IM_COL32(230, 40, 40, 240));
        draw->AddRect(ImVec2(left, top), ImVec2(right, bottom),
                      IM_COL32(255, 255, 255, 235), 0.0f, 0, 1.0f);
    }
}

}  // namespace dv::health
