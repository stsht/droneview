#include "droneview/heroes_backend.h"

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

#include "app/il2cpp/il2cpp_api.h"
#include "app/il2cpp/il2cpp_helpers.h"
#include "app/platform/platform.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "droneview/hero_heads_atlas_png.inc"
#include "droneview/hero_slots.inc"

// ESP "Hero" feature. Borrowed from cpp_rebuild's Show Object "Icon" and
// "Name" features, adapted to droneview-menu's Line backend snapshot walk: a
// portrait from the embedded HeroHead atlas plus the enemy hero's name, drawn
// beside the enemy near the feet.

namespace dv::heroes {
namespace {

constexpr const char* kTag = "droneview-heroes";
constexpr int kResolveRetryFrames = 60;
constexpr float kIconSize = 48.0f;
constexpr float kIconGap = 6.0f;
constexpr float kOffscreenMargin = 128.0f;

struct Vec3 {
    float x;
    float y;
    float z;
};

struct Snapshot {
    std::uint32_t id = 0;
    int camp = 0;
    // Fallback ids. The primary atlas lookup uses m_RoleName: on current
    // builds m_ID is a battle/entity id and m_HeroID is often absent.
    int hero_id = -1;
    int hero_id_alt = -1;
    bool dead = false;
    bool monster = false;
    bool has_foot = false;
    float foot_x = 0.0f;
    float foot_y = 0.0f;
    float foot_z = 0.0f;
    std::string hero_name;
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
std::string g_status = "Hero: waiting for IL2CPP";

app::il2cpp::FieldInfo* g_instance_field = nullptr;
app::il2cpp::FieldInfo* g_camera_field = nullptr;
std::size_t g_player_dict_offset = 0;
std::size_t g_local_player_offset = 0;
std::size_t g_id_offset = 0;
std::size_t g_hero_id_offset = 0;
std::size_t g_camp_offset = 0;
std::size_t g_dead_offset = 0;
std::size_t g_position_offset = 0;
std::size_t g_role_name_offset = 0;
std::size_t g_hero_name_offset = 0;
void* g_world_to_screen = nullptr;
void* g_foot_pos = nullptr;
void* g_entity_screen = nullptr;

std::atomic<bool> g_heroes_enabled{false};

std::mutex g_atlas_mutex;
GLuint g_atlas_texture = 0;
int g_atlas_width = 0;
int g_atlas_height = 0;
int g_atlas_retry_frame = -1;
int g_diag_logs = 0;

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
        g_status = "Hero: BattleManager/ShowEntity not found";
        return false;
    }

    app::il2cpp::FieldInfo* instance =
        helpers.find_field(battle_manager, "Instance");
    app::il2cpp::FieldInfo* player_dict =
        helpers.find_field(battle_manager, "m_dicPlayerShow");
    if (instance == nullptr || player_dict == nullptr) {
        g_status = "Hero: BattleManager fields not found";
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
    g_hero_id_offset = field_offset_or_zero(helpers, show_entity, "m_HeroID");
    if (g_hero_id_offset == 0) {
        g_hero_id_offset =
            field_offset_or_zero(helpers, show_entity, "m_HeroId");
    }
    g_camp_offset =
        field_offset_or_zero(helpers, show_entity, "m_EntityCampType");
    g_dead_offset = field_offset_or_zero(helpers, show_entity, "m_bDeath");
    g_position_offset =
        field_offset_or_zero(helpers, show_entity, "m_vCachePosition");
    g_role_name_offset =
        field_offset_or_zero(helpers, show_entity, "m_RoleName");
    g_hero_name_offset =
        field_offset_or_zero(helpers, show_entity, "m_HeroName");
    if (g_hero_name_offset == 0) {
        g_hero_name_offset =
            field_offset_or_zero(helpers, show_entity, "m_HeroNa");
    }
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
    g_status = "Hero: Ready";
    app::platform::log_info(
        kTag,
        "Hero bindings: playerDict=0x%zx local=0x%zx id=0x%zx heroId=0x%zx "
        "camp=0x%zx dead=0x%zx pos=0x%zx role=0x%zx heroName=0x%zx w2s=%p "
        "foot=%p icon=%p tid=%llu",
        g_player_dict_offset, g_local_player_offset, g_id_offset,
        g_hero_id_offset, g_camp_offset, g_dead_offset, g_position_offset,
        g_role_name_offset, g_hero_name_offset, g_world_to_screen, g_foot_pos,
        g_entity_screen,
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
        snapshot.monster = false;
        // Keep both ids only as a fallback. Hero identity for the atlas is
        // resolved from m_RoleName, because m_ID is a battle/entity id on
        // current builds and m_HeroID is not guaranteed to exist.
        snapshot.hero_id = static_cast<int>(entity_id);
        snapshot.hero_id_alt =
            g_hero_id_offset != 0
                ? read_at<std::int32_t>(entity, g_hero_id_offset, -1)
                : -1;
        snapshot.hero_name =
            read_string(helpers, entity, g_hero_name_offset);
        snapshot.role_name =
            read_string(helpers, entity, g_role_name_offset);

        if (can_project) {
            const Vec3 foot = entity_foot_world(entity);
            const Vec3 projected = project_to_screen(camera, foot);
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
        result.entities.push_back(std::move(snapshot));
    }
    return result;
}

int atlas_slot(int hero_id) {
    for (int i = 0; i < kHeroHeadMapSize; ++i) {
        if (kHeroHeadMap[i].hero_id == hero_id) {
            return kHeroHeadMap[i].slot;
        }
    }
    return -1;
}

std::string normalize_hero_name(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

// The HeroHead atlas is keyed by the game's original hero id, while current
// builds no longer expose that id (m_ID is a battle/entity id and m_HeroID is
// absent). m_RoleName carries the hero display name, so map it to the atlas
// slot through the official hero list instead.
int hero_slot_for_name(const std::string& name) {
    const std::string key = normalize_hero_name(name);
    if (key.empty()) {
        return -1;
    }
    for (int i = 0; i < kHeroNameSlotCount; ++i) {
        if (key == kHeroNameSlots[i].name) {
            return kHeroNameSlots[i].slot;
        }
    }
    return -1;
}

bool ensure_atlas_locked() {
    if (g_atlas_texture != 0) {
        return true;
    }
    // Never latch a failure forever: the first attempt can race a match load
    // or an EGL context change. Retry roughly every two seconds.
    const int frame = ImGui::GetFrameCount();
    if (frame < g_atlas_retry_frame) {
        return false;
    }
    g_atlas_retry_frame = frame + 120;
    int width = 0;
    int height = 0;
    int channels = 0;
    unsigned char* pixels = stbi_load_from_memory(
        kHeroHeadsAtlasPng, static_cast<int>(kHeroHeadsAtlasPngSize), &width,
        &height, &channels, 4);
    if (pixels == nullptr || width <= 0 || height <= 0) {
        app::platform::log_error("droneview", "hero atlas decode failed: %s",
                                 stbi_failure_reason());
        if (pixels != nullptr) {
            stbi_image_free(pixels);
        }
        return false;
    }
    glGenTextures(1, &g_atlas_texture);
    if (g_atlas_texture == 0) {
        app::platform::log_error("droneview",
                                 "hero atlas glGenTextures failed");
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
    app::platform::log_info("droneview", "hero atlas loaded %dx%d texture=%u",
                            width, height,
                            static_cast<unsigned>(g_atlas_texture));
    return true;
}

bool draw_hero_icon_slot(ImDrawList* draw, int slot, const ImVec2& center,
                         float size, float rounding) {
    if (draw == nullptr || slot < 0 || size <= 0.0f) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_atlas_mutex);
    if (!ensure_atlas_locked()) {
        return false;
    }
    const float cell = static_cast<float>(kHeroHeadCell);
    const int col = slot % kHeroHeadCols;
    const int row = slot / kHeroHeadCols;
    const ImVec2 uv0(static_cast<float>(col) * cell /
                         static_cast<float>(g_atlas_width),
                     static_cast<float>(row) * cell /
                         static_cast<float>(g_atlas_height));
    const ImVec2 uv1(static_cast<float>(col + 1) * cell /
                         static_cast<float>(g_atlas_width),
                     static_cast<float>(row + 1) * cell /
                         static_cast<float>(g_atlas_height));
    const ImVec2 p0(center.x - size * 0.5f, center.y - size * 0.5f);
    const ImVec2 p1(center.x + size * 0.5f, center.y + size * 0.5f);
    draw->AddImageRounded(
        reinterpret_cast<ImTextureID>(
            static_cast<std::intptr_t>(g_atlas_texture)),
        p0, p1, uv0, uv1, IM_COL32_WHITE, rounding);
    return true;
}

void draw_name(ImDrawList* draw, const ImVec2& pos, const char* text,
               ImU32 color) {
    if (text == nullptr || *text == '\0') {
        return;
    }
    draw->AddText(ImVec2(pos.x + 1.0f, pos.y + 1.0f),
                  IM_COL32(0, 0, 0, 220), text);
    draw->AddText(pos, color, text);
}

}  // namespace

void shutdown() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_resolved = false;
        g_retry = 0;
        g_instance_field = nullptr;
        g_camera_field = nullptr;
        g_world_to_screen = nullptr;
        g_foot_pos = nullptr;
        g_entity_screen = nullptr;
        g_status = "shutdown";
    }
    g_heroes_enabled.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_atlas_mutex);
    if (g_atlas_texture != 0) {
        glDeleteTextures(1, &g_atlas_texture);
        g_atlas_texture = 0;
    }
    g_atlas_retry_frame = -1;
    g_atlas_width = 0;
    g_atlas_height = 0;
    g_diag_logs = 0;
}

void reset_for_context_loss() {
    // The old EGL context is gone, so deleting the texture here is invalid.
    // Forget it and let the next frame create a fresh one in the new context.
    std::lock_guard<std::mutex> lock(g_atlas_mutex);
    g_atlas_texture = 0;
    g_atlas_retry_frame = -1;
    g_atlas_width = 0;
    g_atlas_height = 0;
}

bool ready() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_resolved;
}

std::string status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void set_heroes_enabled(bool enabled) {
    g_heroes_enabled.store(enabled, std::memory_order_release);
}

bool heroes_enabled() {
    return g_heroes_enabled.load(std::memory_order_acquire);
}

void render() {
    if (!g_heroes_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!app::il2cpp::api().ready()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status = "Hero: waiting for IL2CPP bindings";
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
    if (snapshot.entities.empty()) {
        return;
    }

    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float font_size = ImGui::GetFontSize();
    const float radius = kIconSize * 0.5f;

    for (const Snapshot& entity : snapshot.entities) {
        if (entity.monster || entity.dead || entity.id == 0 ||
            !entity.has_foot) {
            continue;
        }
        // Enemy heroes only.
        if (snapshot.local_camp_known &&
            entity.camp == snapshot.local_camp) {
            continue;
        }
        if (!std::isfinite(entity.foot_x) || !std::isfinite(entity.foot_y)) {
            continue;
        }
        if (entity.foot_x < -kOffscreenMargin ||
            entity.foot_y < -kOffscreenMargin ||
            entity.foot_x > display.x + kOffscreenMargin ||
            entity.foot_y > display.y + kOffscreenMargin) {
            continue;
        }

        const ImU32 color = IM_COL32(255, 80, 80, 235);
        const ImVec2 center(entity.foot_x, entity.foot_y - radius - 2.0f);

        // Resolve the atlas slot from the hero display name first: current
        // builds no longer expose the original hero id that keys the atlas
        // (m_ID is a battle/entity id and m_HeroID is absent). Fall back to
        // the id lookups only when the name is unknown.
        const std::string& display_source =
            !entity.role_name.empty() ? entity.role_name : entity.hero_name;
        int slot = hero_slot_for_name(display_source);
        if (slot < 0 && !entity.hero_name.empty()) {
            slot = hero_slot_for_name(entity.hero_name);
        }
        int icon_id = -1;
        if (slot < 0) {
            icon_id = entity.hero_id;
            slot = atlas_slot(icon_id);
            if (slot < 0 && entity.hero_id_alt >= 0) {
                icon_id = entity.hero_id_alt;
                slot = atlas_slot(icon_id);
            }
        }
        if (g_diag_logs < 8) {
            ++g_diag_logs;
            const char* diag_name = !entity.role_name.empty()
                                        ? entity.role_name.c_str()
                                        : entity.hero_name.c_str();
            const std::string normalized = normalize_hero_name(display_source);
            app::platform::log_info(
                "droneview",
                "hero icon: name='%s' normalized='%s' mID=%d mHeroID=%d "
                "slot=%d",
                diag_name != nullptr ? diag_name : "", normalized.c_str(),
                entity.hero_id, entity.hero_id_alt, slot);
        }

        draw->AddCircleFilled(center, radius + 2.0f,
                              IM_COL32(20, 24, 32, 220));
        if (!draw_hero_icon_slot(draw, slot, center, kIconSize, radius)) {
            const char* label = !entity.hero_name.empty()
                                    ? entity.hero_name.c_str()
                                    : entity.role_name.c_str();
            if (label != nullptr && *label != '\0') {
                char initial[2] = {label[0], '\0'};
                const ImVec2 text_size = ImGui::CalcTextSize(initial);
                draw->AddText(
                    ImVec2(center.x - text_size.x * 0.5f,
                           center.y - text_size.y * 0.5f),
                    color, initial);
            }
        }
        draw->AddCircle(center, radius + 1.0f, color, 0, 1.5f);

        // Name to the right of the portrait (esp_hero.jpg style). Prefer the
        // hero name and fall back to the player role name.
        const char* name = !entity.hero_name.empty()
                               ? entity.hero_name.c_str()
                               : entity.role_name.c_str();
        draw_name(draw,
                  ImVec2(center.x + radius + kIconGap,
                         center.y - font_size * 0.5f),
                  name, IM_COL32(255, 255, 255, 245));
    }
}

}  // namespace dv::heroes
