#include "droneview/minimap_backend.h"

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

#include <GLES3/gl3.h>

#include "imgui.h"
#include "stb_image.h"

#include "app/il2cpp/il2cpp_api.h"
#include "app/il2cpp/il2cpp_helpers.h"
#include "app/platform/platform.h"
#include "droneview/hero_heads_atlas_png.inc"
#include "droneview/hero_slots.inc"

namespace dv::minimap {
namespace {

constexpr const char* kTag = "droneview-minimap";
constexpr int kResolveRetryFrames = 60;
constexpr int kAtlasCell = 128;
constexpr int kAtlasCols = 16;
constexpr float kMapScaleX = 2.9f;
constexpr float kMapScaleY = 2.9f;
constexpr float kMapCenterX = 2.0f;
constexpr float kMapCenterY = 2.0f;
constexpr float kPi = 3.14159265358979323846f;

struct Vec3 { float x, y, z; };

struct Entity {
    std::uint32_t id = 0;
    int camp = 0;
    bool dead = false;
    Vec3 position{};
    int hp = 0;
    int hp_max = 0;
    std::string role_name;
};

std::atomic<bool> g_enabled{false};
std::mutex g_mutex;
bool g_resolved = false;
int g_retry = 0;
std::string g_status = "Minimap: waiting for IL2CPP";
app::il2cpp::FieldInfo* g_instance_field = nullptr;
std::size_t g_player_dict_offset = 0;
std::size_t g_local_player_offset = 0;
std::size_t g_id_offset = 0;
std::size_t g_camp_offset = 0;
std::size_t g_dead_offset = 0;
std::size_t g_position_offset = 0;
std::size_t g_hp_offset = 0;
std::size_t g_hp_max_offset = 0;
std::size_t g_role_name_offset = 0;

std::mutex g_atlas_mutex;
GLuint g_atlas_texture = 0;
int g_atlas_width = 0;
int g_atlas_height = 0;
int g_atlas_retry_frame = -1;

float g_pos_x = 0.0f;
float g_pos_y = 0.0f;
float g_width = 310.0f;
float g_height = 310.0f;
float g_icon_size = 10.0f;
bool g_flip = false;

thread_local void* t_il2cpp_thread = nullptr;
thread_local bool t_attach_warned = false;

bool attach_current_thread() {
    if (t_il2cpp_thread != nullptr) return true;
    auto& api = app::il2cpp::api();
    if (api.thread_attach == nullptr || api.domain_get == nullptr) {
        if (!t_attach_warned) {
            app::platform::log_error(kTag, "il2cpp thread attach unavailable");
            t_attach_warned = true;
        }
        return false;
    }
    auto* domain = api.domain_get();
    if (domain == nullptr) return false;
    t_il2cpp_thread = api.thread_attach(domain);
    return t_il2cpp_thread != nullptr;
}

template <typename T>
T read_at(const void* base, std::size_t offset, T fallback = T{}) {
    if (base == nullptr) return fallback;
    T value{};
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset,
                sizeof(T));
    return value;
}

void* read_pointer_at(const void* base, std::size_t offset) {
    return read_at<void*>(base, offset, nullptr);
}

std::size_t field_offset(app::il2cpp::Helpers& helpers,
                         app::il2cpp::Class* klass, const char* name) {
    if (klass == nullptr) return 0;
    auto* field = helpers.find_field(klass, name);
    return field != nullptr ? helpers.field_offset(field) : 0;
}

app::il2cpp::Class* find_class(app::il2cpp::Helpers& helpers,
                               const char* image, const char* name) {
    auto* klass = helpers.find_class(image, "", name);
    return klass != nullptr ? klass : helpers.find_class_any_image("", name);
}

std::string read_string(app::il2cpp::Helpers& helpers, const void* entity,
                        std::size_t offset) {
    if (offset == 0) return {};
    void* value = read_pointer_at(entity, offset);
    if (value == nullptr) return {};
    return helpers.string_to_utf8(
        reinterpret_cast<app::il2cpp::String*>(value));
}

bool resolve_locked() {
    auto& api = app::il2cpp::api();
    app::il2cpp::Helpers helpers(api);
    auto* battle = find_class(helpers, "Assembly-CSharp.dll", "BattleManager");
    auto* show = find_class(helpers, "Assembly-CSharp.dll", "ShowEntity");
    if (battle == nullptr || show == nullptr) {
        g_status = "Minimap: BattleManager/ShowEntity not found";
        return false;
    }

    g_instance_field = helpers.find_field(battle, "Instance");
    auto* players = helpers.find_field(battle, "m_dicPlayerShow");
    if (g_instance_field == nullptr || players == nullptr) {
        g_status = "Minimap: BattleManager fields not found";
        return false;
    }

    g_player_dict_offset = helpers.field_offset(players);
    g_local_player_offset = field_offset(helpers, battle, "m_LocalPlayerShow");
    g_id_offset = field_offset(helpers, show, "m_ID");
    g_camp_offset = field_offset(helpers, show, "m_EntityCampType");
    g_dead_offset = field_offset(helpers, show, "m_bDeath");
    g_position_offset = field_offset(helpers, show, "m_vCachePosition");
    g_hp_offset = field_offset(helpers, show, "m_Hp");
    g_hp_max_offset = field_offset(helpers, show, "m_HpMax");
    g_role_name_offset = field_offset(helpers, show, "m_RoleName");

    // Keep the same recovered fallbacks already used by Line/Hero backends.
    if (g_player_dict_offset == 0) g_player_dict_offset = 0x60;
    if (g_local_player_offset == 0) g_local_player_offset = 0x48;
    if (g_id_offset == 0) g_id_offset = 0x18c;
    if (g_camp_offset == 0) g_camp_offset = 0xd0;
    if (g_dead_offset == 0) g_dead_offset = 0xc5;
    if (g_position_offset == 0) g_position_offset = 0x28c;
    if (g_role_name_offset == 0) g_role_name_offset = 0x460;

    g_resolved = true;
    g_status = "Minimap: Ready";
    app::platform::log_info(
        kTag,
        "bindings: players=0x%zx local=0x%zx id=0x%zx camp=0x%zx "
        "dead=0x%zx pos=0x%zx hp=0x%zx hpMax=0x%zx role=0x%zx",
        g_player_dict_offset, g_local_player_offset, g_id_offset,
        g_camp_offset, g_dead_offset, g_position_offset, g_hp_offset,
        g_hp_max_offset, g_role_name_offset);
    return true;
}

std::vector<Entity> snapshot_locked(int& local_camp, bool& camp_known) {
    std::vector<Entity> result;
    local_camp = 0;
    camp_known = false;
    if (!g_resolved || g_instance_field == nullptr) return result;

    auto& api = app::il2cpp::api();
    app::il2cpp::Helpers helpers(api);
    void* manager = nullptr;
    if (!helpers.get_static_field(g_instance_field, &manager, sizeof(manager)) ||
        manager == nullptr) return result;

    void* local = read_pointer_at(manager, g_local_player_offset);
    if (local != nullptr) {
        local_camp = read_at<int>(local, g_camp_offset, 0);
        camp_known = local_camp != 0;
    }

    void* dictionary = read_pointer_at(manager, g_player_dict_offset);
    if (dictionary == nullptr) return result;
    const int count = read_at<int>(dictionary, 0x20, 0);
    void* entries = read_pointer_at(dictionary, 0x18);
    if (count <= 0 || count > 4096 || entries == nullptr) return result;

    std::set<std::uint32_t> seen;
    constexpr std::size_t kEntrySize = 0x18;
    constexpr std::size_t kEntryValue = 0x10;
    const auto* data = static_cast<const std::uint8_t*>(entries) + 0x20;
    for (int i = 0; i < count; ++i) {
        const auto* entry = data + static_cast<std::size_t>(i) * kEntrySize;
        void* entity = read_at<void*>(entry, kEntryValue, nullptr);
        if (entity == nullptr) continue;
        const auto key = read_at<std::uint32_t>(entry, 0x8, 0);
        const auto entity_id = read_at<std::uint32_t>(entity, g_id_offset, 0);
        const auto id = key != 0 ? key : entity_id;
        if (id != 0 && !seen.insert(id).second) continue;

        Entity item;
        item.id = id;
        item.camp = read_at<int>(entity, g_camp_offset, 0);
        item.dead = read_at<std::uint8_t>(entity, g_dead_offset, 0) != 0;
        item.position = read_at<Vec3>(entity, g_position_offset, Vec3{});
        item.hp = g_hp_offset != 0 ? read_at<int>(entity, g_hp_offset, 0) : 0;
        item.hp_max = g_hp_max_offset != 0
                          ? read_at<int>(entity, g_hp_max_offset, 0)
                          : 0;
        item.role_name = read_string(helpers, entity, g_role_name_offset);
        if (std::isfinite(item.position.x) && std::isfinite(item.position.z)) {
            result.push_back(std::move(item));
        }
    }
    return result;
}

std::string normalize_name(const std::string& name) {
    std::string result;
    result.reserve(name.size());
    for (char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') result.push_back(static_cast<char>(c - 'A' + 'a'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            result.push_back(static_cast<char>(c));
    }
    return result;
}

int hero_slot(const std::string& name) {
    const std::string key = normalize_name(name);
    if (key.empty()) return -1;
    for (std::size_t i = 0; i < sizeof(kHeroNameSlots) / sizeof(kHeroNameSlots[0]); ++i)
        if (key == kHeroNameSlots[i].name) return kHeroNameSlots[i].slot;
    return -1;
}

bool ensure_atlas_locked() {
    if (g_atlas_texture != 0) return true;
    if (ImGui::GetFrameCount() < g_atlas_retry_frame) return false;
    g_atlas_retry_frame = ImGui::GetFrameCount() + 120;

    int width = 0, height = 0, channels = 0;
    unsigned char* pixels = stbi_load_from_memory(
        kHeroHeadsAtlasPng, static_cast<int>(kHeroHeadsAtlasPngSize),
        &width, &height, &channels, 4);
    if (pixels == nullptr || width <= 0 || height <= 0) {
        app::platform::log_error(kTag, "hero atlas decode failed: %s",
                                 stbi_failure_reason());
        if (pixels != nullptr) stbi_image_free(pixels);
        return false;
    }

    glGenTextures(1, &g_atlas_texture);
    if (g_atlas_texture == 0) {
        stbi_image_free(pixels);
        return false;
    }
    glBindTexture(GL_TEXTURE_2D, g_atlas_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, pixels);
    glBindTexture(GL_TEXTURE_2D, 0);
    stbi_image_free(pixels);
    g_atlas_width = width;
    g_atlas_height = height;
    g_atlas_retry_frame = -1;
    app::platform::log_info(kTag, "hero atlas ready %dx%d", width, height);
    return true;
}

void draw_hero(ImDrawList* draw, int slot, const ImVec2& center, float size,
               int hp, int hp_max) {
    const float radius = size * 0.5f;
    draw->AddCircleFilled(center, radius + 1.5f, IM_COL32(15, 20, 27, 230), 24);
    if (slot >= 0) {
        std::lock_guard<std::mutex> lock(g_atlas_mutex);
        if (ensure_atlas_locked()) {
            const float cell = static_cast<float>(kAtlasCell);
            const int col = slot % kAtlasCols;
            const int row = slot / kAtlasCols;
            const ImVec2 uv0(col * cell / g_atlas_width,
                             row * cell / g_atlas_height);
            const ImVec2 uv1((col + 1) * cell / g_atlas_width,
                             (row + 1) * cell / g_atlas_height);
            draw->AddImageRounded(
                reinterpret_cast<ImTextureID>(
                    static_cast<std::intptr_t>(g_atlas_texture)),
                ImVec2(center.x - radius, center.y - radius),
                ImVec2(center.x + radius, center.y + radius),
                uv0, uv1, IM_COL32_WHITE, radius);
        }
    }
    draw->AddCircle(center, radius + 1.0f, IM_COL32(255, 80, 80, 245),
                    24, 1.5f);
    if (hp_max > 0) {
        const float fraction = std::clamp(
            static_cast<float>(hp) / static_cast<float>(hp_max), 0.0f, 1.0f);
        const ImU32 health = fraction > 0.5f
            ? IM_COL32(80, 230, 110, 245)
            : (fraction > 0.25f ? IM_COL32(255, 190, 60, 245)
                                : IM_COL32(255, 70, 70, 245));
        draw->PathArcTo(center, radius + 3.0f, -kPi * 0.5f,
                        -kPi * 0.5f + kPi * 2.0f * fraction, 32);
        draw->PathStroke(health, ImDrawFlags_None, 2.0f);
    }
}

// Port of TMH XYZ/DrawMinimap.h CoordinateMap(). It intentionally draws no
// map texture: the border is the alignment reference for the game's map.
ImVec2 coordinate_map(const Vec3& position) {
    const float x = g_pos_x;
    const float y = g_pos_y;
    const float w = g_width;
    const float h = g_height;
    const ImVec2 center_map(w / kMapCenterX, h / kMapCenterY);
    const float scale_x = ((position.x * w) - (position.z * h)) / w;
    const float scale_y = -((position.x * w) + (position.z * h)) / h;
    const float px = x + scale_x * kMapScaleX + center_map.x + 2.5f;
    const float py = y + scale_y * kMapScaleY + center_map.y + 2.5f;
    const float clamped_x = std::clamp(px, x, x + w);
    const float clamped_y = std::clamp(py, y, y + h);
    if (g_flip) {
        return ImVec2(x + w - (clamped_x - x),
                      y + h - (clamped_y - y));
    }
    return ImVec2(clamped_x, clamped_y);
}

}  // namespace

void set_enabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_release);
}

void set_position(float x, float y) {
    if (std::isfinite(x)) g_pos_x = x;
    if (std::isfinite(y)) g_pos_y = y;
}

void set_size(float width, float height) {
    if (std::isfinite(width)) g_width = std::max(50.0f, width);
    if (std::isfinite(height)) g_height = std::max(50.0f, height);
}

void set_icon_size(float size) {
    if (std::isfinite(size)) g_icon_size = std::clamp(size, 8.0f, 80.0f);
}

void set_flip(bool enabled) {
    g_flip = enabled;
}

void render() {
    if (!g_enabled.load(std::memory_order_acquire)) return;
    if (!app::il2cpp::api().ready()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status = "Minimap: waiting for IL2CPP bindings";
        return;
    }
    attach_current_thread();

    std::vector<Entity> entities;
    int local_camp = 0;
    bool camp_known = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_resolved) {
            if (g_retry > 0) --g_retry;
            else if (!resolve_locked()) g_retry = kResolveRetryFrames;
        }
        if (g_resolved) entities = snapshot_locked(local_camp, camp_known);
    }

    // Only show the border and markers once the local player is present in a
    // live match; this avoids leaving a floating rectangle in menus/lobbies.
    bool local_present = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_resolved && g_instance_field != nullptr) {
            auto& api = app::il2cpp::api();
            app::il2cpp::Helpers helpers(api);
            void* manager = nullptr;
            if (helpers.get_static_field(g_instance_field, &manager,
                                         sizeof(manager)) && manager != nullptr)
                local_present = read_pointer_at(manager, g_local_player_offset) != nullptr;
        }
    }
    if (!local_present) return;

    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImVec2 top_left(g_pos_x, g_pos_y);
    const ImVec2 bottom_right(g_pos_x + g_width, g_pos_y + g_height);
    draw->AddRect(top_left, bottom_right, IM_COL32(255, 255, 255, 235),
                  0.0f, ImDrawFlags_None, 1.5f);

    for (const Entity& entity : entities) {
        if (entity.dead || entity.id == 0 ||
            (camp_known && entity.camp == local_camp)) continue;
        const ImVec2 point = coordinate_map(entity.position);
        draw_hero(draw, hero_slot(entity.role_name), point, g_icon_size,
                  entity.hp, entity.hp_max);
    }
}

void shutdown() {
    g_enabled.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_resolved = false;
        g_retry = 0;
        g_instance_field = nullptr;
        g_status = "shutdown";
    }
    std::lock_guard<std::mutex> atlas_lock(g_atlas_mutex);
    if (g_atlas_texture != 0) {
        glDeleteTextures(1, &g_atlas_texture);
        g_atlas_texture = 0;
    }
    g_atlas_width = 0;
    g_atlas_height = 0;
    g_atlas_retry_frame = -1;
}

void reset_for_context_loss() {
    std::lock_guard<std::mutex> lock(g_atlas_mutex);
    // The previous EGL context is gone; never delete its GL texture here.
    g_atlas_texture = 0;
    g_atlas_width = 0;
    g_atlas_height = 0;
    g_atlas_retry_frame = -1;
}

}  // namespace dv::minimap
