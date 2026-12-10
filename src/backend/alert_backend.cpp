#include "droneview/alert_backend.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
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

#include "droneview/heroes_backend.h"

// ESP "Player Alert" feature. Borrowed from cpp_rebuild's Show Object
// "Player Alert" idea, adapted to the reference image: for every enemy hero
// within 15 m that is off-screen, draw a hero portrait and "[N M]" distance at
// the screen edge in the enemy's direction.

namespace dv::alert {
namespace {

constexpr const char* kTag = "droneview-alert";
constexpr int kResolveRetryFrames = 60;
constexpr float kAlertDistance = 15.0f;
constexpr float kPortraitSize = 56.0f;
constexpr float kPortraitRadius = kPortraitSize * 0.5f;
constexpr float kEdgeInset = kPortraitRadius + 8.0f;
constexpr float kMinSpacing = 76.0f;
constexpr ImU32 kRingColor = IM_COL32(255, 60, 200, 255);

struct Vec3 {
    float x;
    float y;
    float z;
};

struct Snapshot {
    std::uint32_t id = 0;
    int camp = 0;
    bool dead = false;
    float distance = 0.0f;
    std::string role_name;
    bool has_screen = false;
    float screen_x = 0.0f;
    float screen_y = 0.0f;
    float screen_z = 0.0f;
};

struct SnapshotResult {
    bool have_local = false;
    bool local_camp_known = false;
    int local_camp = 0;
    std::vector<Snapshot> entities;
};

std::mutex g_mutex;
bool g_resolved = false;
int g_retry = 0;
std::string g_status = "Alert: waiting for IL2CPP";
int g_diag_logs = 0;

app::il2cpp::FieldInfo* g_instance_field = nullptr;
app::il2cpp::FieldInfo* g_camera_field = nullptr;
std::size_t g_player_dict_offset = 0;
std::size_t g_local_player_offset = 0;
std::size_t g_id_offset = 0;
std::size_t g_camp_offset = 0;
std::size_t g_dead_offset = 0;
std::size_t g_position_offset = 0;
std::size_t g_role_name_offset = 0;
void* g_world_to_screen = nullptr;
void* g_head_pos = nullptr;
void* g_foot_pos = nullptr;
void* g_entity_screen = nullptr;

std::atomic<bool> g_alert_enabled{false};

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
        g_status = "Alert: BattleManager/ShowEntity not found";
        return false;
    }

    app::il2cpp::FieldInfo* instance =
        helpers.find_field(battle_manager, "Instance");
    app::il2cpp::FieldInfo* player_dict =
        helpers.find_field(battle_manager, "m_dicPlayerShow");
    if (instance == nullptr || player_dict == nullptr) {
        g_status = "Alert: BattleManager fields not found";
        return false;
    }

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
    g_status = "Alert: Ready";
    app::platform::log_info(
        kTag,
        "Alert bindings: playerDict=0x%zx local=0x%zx id=0x%zx camp=0x%zx "
        "dead=0x%zx pos=0x%zx role=0x%zx w2s=%p head=%p foot=%p icon=%p "
        "tid=%llu",
        g_player_dict_offset, g_local_player_offset, g_id_offset,
        g_camp_offset, g_dead_offset, g_position_offset, g_role_name_offset,
        g_world_to_screen, g_head_pos, g_foot_pos, g_entity_screen,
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

bool usable_screen(const Vec3& value) {
    return finite_vec3(value) && (value.x != 0.0f || value.y != 0.0f);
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

    void* local_player = read_pointer_at(battle_manager, g_local_player_offset);
    float local_x = 0.0f;
    float local_z = 0.0f;
    if (local_player != nullptr) {
        result.have_local = true;
        result.local_camp = read_at<int>(local_player, g_camp_offset, 0);
        result.local_camp_known = result.local_camp != 0;
        local_x = read_at<float>(local_player, g_position_offset, 0.0f);
        local_z = read_at<float>(local_player, g_position_offset + 8, 0.0f);
    }
    if (!result.have_local) {
        return result;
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
        snapshot.role_name =
            read_string(helpers, entity, g_role_name_offset);

        const float x = read_at<float>(entity, g_position_offset, 0.0f);
        const float z = read_at<float>(entity, g_position_offset + 8, 0.0f);
        const float dx = x - local_x;
        const float dz = z - local_z;
        snapshot.distance = std::sqrt(dx * dx + dz * dz);
        if (!(snapshot.distance <= kAlertDistance)) {
            continue;
        }

        if (can_project) {
            Vec3 projected = project_to_screen(camera, entity_head_world(entity));
            if (!usable_screen(projected)) {
                projected = project_to_screen(camera, entity_foot_world(entity));
            }
            if (usable_screen(projected)) {
                snapshot.screen_x = projected.x;
                snapshot.screen_y = flip_screen_y(projected.y);
                snapshot.screen_z = projected.z;
                snapshot.has_screen = true;
            }
        } else if (g_entity_screen != nullptr) {
            using ScreenFn = Vec3 (*)(void*);
            const Vec3 screen =
                reinterpret_cast<ScreenFn>(g_entity_screen)(entity);
            if (usable_screen(screen)) {
                snapshot.screen_x = screen.x;
                snapshot.screen_y = screen.y;
                snapshot.screen_z = 1.0f;
                snapshot.has_screen = true;
            }
        }
        result.entities.push_back(std::move(snapshot));
    }
    return result;
}

enum class Edge { Top = 0, Right = 1, Bottom = 2, Left = 3 };

struct EdgeAlert {
    Edge edge = Edge::Top;
    float along = 0.0f;
    float dir_x = 0.0f;
    float dir_y = 0.0f;
    float distance = 0.0f;
    int slot = -1;
    std::string role_name;
};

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
    g_alert_enabled.store(false, std::memory_order_release);
}

bool ready() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_resolved;
}

std::string status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void set_alert_enabled(bool enabled) {
    g_alert_enabled.store(enabled, std::memory_order_release);
}

bool alert_enabled() {
    return g_alert_enabled.load(std::memory_order_acquire);
}

void render() {
    if (!g_alert_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!app::il2cpp::api().ready()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status = "Alert: waiting for IL2CPP bindings";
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

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float center_x = display.x * 0.5f;
    const float center_y = display.y * 0.5f;
    const float left = kEdgeInset;
    const float right = display.x - kEdgeInset;
    const float top = kEdgeInset;
    const float bottom = display.y - kEdgeInset;
    if (right <= left || bottom <= top) {
        return;
    }

    std::vector<EdgeAlert> alerts;
    for (const Snapshot& entity : snapshot.entities) {
        if (entity.dead || entity.id == 0 || !entity.has_screen) {
            continue;
        }
        if (snapshot.local_camp_known &&
            entity.camp == snapshot.local_camp) {
            continue;
        }
        // Only off-screen enemies. A projection with z <= 0 is behind the
        // camera and therefore always off-screen.
        const bool on_screen =
            entity.screen_z > 0.0f && entity.screen_x >= 0.0f &&
            entity.screen_x <= display.x && entity.screen_y >= 0.0f &&
            entity.screen_y <= display.y;
        if (on_screen) {
            continue;
        }

        float dir_x = entity.screen_x - center_x;
        float dir_y = entity.screen_y - center_y;
        // Unity mirrors points behind the camera; invert to point at the
        // actual side of the screen.
        if (entity.screen_z <= 0.0f) {
            dir_x = -dir_x;
            dir_y = -dir_y;
        }
        const float length = std::sqrt(dir_x * dir_x + dir_y * dir_y);
        if (!std::isfinite(length) || length < 1.0f) {
            continue;
        }
        dir_x /= length;
        dir_y /= length;

        float tx = 1.0e9f;
        float ty = 1.0e9f;
        if (dir_x > 0.0001f) {
            tx = (right - center_x) / dir_x;
        } else if (dir_x < -0.0001f) {
            tx = (left - center_x) / dir_x;
        }
        if (dir_y > 0.0001f) {
            ty = (bottom - center_y) / dir_y;
        } else if (dir_y < -0.0001f) {
            ty = (top - center_y) / dir_y;
        }
        const float t = std::min(tx, ty);
        if (!std::isfinite(t) || t <= 0.0f) {
            continue;
        }
        const float px = center_x + dir_x * t;
        const float py = center_y + dir_y * t;

        EdgeAlert alert;
        alert.dir_x = dir_x;
        alert.dir_y = dir_y;
        alert.distance = entity.distance;
        alert.role_name = entity.role_name;
        alert.slot = dv::heroes::portrait_slot_for_name(entity.role_name);
        if (px <= left + 0.5f) {
            alert.edge = Edge::Left;
            alert.along = py;
        } else if (px >= right - 0.5f) {
            alert.edge = Edge::Right;
            alert.along = py;
        } else if (py <= top + 0.5f) {
            alert.edge = Edge::Top;
            alert.along = px;
        } else {
            alert.edge = Edge::Bottom;
            alert.along = px;
        }
        alerts.push_back(std::move(alert));
    }
    if (alerts.empty()) {
        return;
    }

    // Stack alerts that share an edge so they do not overlap. Their order is
    // kept by position along the edge.
    for (int edge = 0; edge < 4; ++edge) {
        std::vector<std::size_t> indices;
        for (std::size_t i = 0; i < alerts.size(); ++i) {
            if (static_cast<int>(alerts[i].edge) == edge) {
                indices.push_back(i);
            }
        }
        if (indices.empty()) {
            continue;
        }
        const bool horizontal =
            alerts[indices.front()].edge == Edge::Top ||
            alerts[indices.front()].edge == Edge::Bottom;
        const float lo = horizontal ? left : top;
        const float hi = horizontal ? right : bottom;
        std::sort(indices.begin(), indices.end(),
                  [&](std::size_t a, std::size_t b) {
                      return alerts[a].along < alerts[b].along;
                  });
        float spacing = kMinSpacing;
        const float span = hi - lo;
        if (indices.size() > 1 &&
            spacing * static_cast<float>(indices.size() - 1) > span) {
            spacing = span / static_cast<float>(indices.size() - 1);
        }
        float average = 0.0f;
        for (std::size_t index : indices) {
            average += alerts[index].along;
        }
        average /= static_cast<float>(indices.size());
        const float total = spacing * static_cast<float>(indices.size() - 1);
        float start = average - total * 0.5f;
        start = std::max(lo, std::min(start, hi - total));
        for (std::size_t i = 0; i < indices.size(); ++i) {
            alerts[indices[i]].along = start + spacing * static_cast<float>(i);
        }
    }

    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const float font_size = ImGui::GetFontSize();
    for (const EdgeAlert& alert : alerts) {
        float px = center_x;
        float py = center_y;
        switch (alert.edge) {
            case Edge::Top:
                px = alert.along;
                py = top;
                break;
            case Edge::Right:
                px = right;
                py = alert.along;
                break;
            case Edge::Bottom:
                px = alert.along;
                py = bottom;
                break;
            case Edge::Left:
                px = left;
                py = alert.along;
                break;
        }

        if (g_diag_logs < 8) {
            ++g_diag_logs;
            app::platform::log_info(
                "droneview",
                "alert: name='%s' dist=%.1f slot=%d edge=%d pos=(%.1f,%.1f)",
                alert.role_name.c_str(), alert.distance, alert.slot,
                static_cast<int>(alert.edge), px, py);
        }

        draw->AddCircleFilled(ImVec2(px, py), kPortraitRadius + 3.0f,
                              IM_COL32(20, 24, 32, 220));
        if (alert.slot < 0 ||
            !dv::heroes::draw_portrait(draw, alert.slot, px, py,
                                       kPortraitSize, kPortraitRadius)) {
            const char* label = alert.role_name.c_str();
            if (label != nullptr && *label != '\0') {
                char initial[2] = {label[0], '\0'};
                const ImVec2 text_size = ImGui::CalcTextSize(initial);
                draw->AddText(ImVec2(px - text_size.x * 0.5f,
                                     py - text_size.y * 0.5f),
                              IM_COL32(255, 255, 255, 245), initial);
            }
        }
        draw->AddCircle(ImVec2(px, py), kPortraitRadius + 2.0f, kRingColor, 0,
                        3.0f);

        char distance_text[32];
        std::snprintf(distance_text, sizeof(distance_text), "[%d M]",
                      static_cast<int>(std::lround(alert.distance)));
        const ImVec2 text_size = ImGui::CalcTextSize(distance_text);
        float text_x = px - text_size.x * 0.5f;
        float text_y = py + kPortraitRadius + 4.0f;
        if (text_y + text_size.y > display.y - 2.0f) {
            text_y = py - kPortraitRadius - text_size.y - 4.0f;
        }
        text_x = std::max(2.0f, std::min(text_x, display.x - text_size.x - 2.0f));
        draw->AddText(ImVec2(text_x + 1.0f, text_y + 1.0f),
                      IM_COL32(0, 0, 0, 220), distance_text);
        draw->AddText(ImVec2(text_x, text_y),
                      IM_COL32(255, 255, 255, 245), distance_text);
    }
}

}  // namespace dv::alert
