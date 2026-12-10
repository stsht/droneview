#include "droneview/cdspell_backend.h"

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

// ESP "Player CD Spell". cpp_rebuild only declares the menu label (its docs
// mark it not_implemented), so this backend implements it from the IL2CPP
// dump: the enemy's battle spell is ShowPlayer.m_iSummonSkillId, and its
// cooldown lives in the same ShowCoolDownComp._dicCD dictionary that the
// ultimate reader uses. A blue dot marks a ready spell; otherwise the
// remaining seconds are shown.

namespace dv::cdspell {
namespace {

constexpr const char* kTag = "droneview-cdspell";
constexpr int kResolveRetryFrames = 60;
constexpr float kOffscreenMargin = 160.0f;
constexpr float kPortraitRadius = 24.0f;
constexpr float kPortraitGap = 6.0f;
// Matches the ESP Hero layout: the portrait + name cluster renders below the
// feet with this gap above the icon.
constexpr float kFeetGap = 8.0f;
constexpr float kReadyDotRadius = 9.0f;
// The ultimate indicator is anchored just above the hero's head so it clears
// the game's native in-game name tag. The gap scales with the hero's on-screen
// height (head->foot projection) so it stays above the name at any camera
// zoom. Tune kHeadNameRatio up if the tag still overlaps, down if the
// indicator floats too high.
constexpr float kHeadNameRatio = 0.15f;
constexpr float kHeadGap = 6.0f;
constexpr float kHeadClearanceMin = 40.0f;
constexpr float kHeadClearanceMax = 90.0f;
constexpr float kHeadClearanceFallback = 48.0f;
constexpr ImU32 kReadyColor = IM_COL32(50, 120, 255, 255);
constexpr ImU32 kReadyRing = IM_COL32(5, 15, 40, 220);
constexpr ImU32 kCoolingColor = IM_COL32(255, 255, 255, 245);
constexpr ImU32 kUnknownColor = IM_COL32(255, 180, 60, 245);
// Horizontal shift so the spell indicator sits to the left of the ultimate
// (green) indicator, which is centered on the head.
constexpr float kSpellOffsetX = 26.0f;

struct Vec3 {
    float x;
    float y;
    float z;
};

struct SkillState {
    int skill_id = 0;
    bool available = false;
    bool logic = false;
    bool ready = false;
    bool unknown = false;
    int seconds = 0;
    bool entry_found = false;
    bool is_cd = false;
    int raw_int = 0;
    float raw_float = 0.0f;
    std::uint64_t raw_u64 = 0;
    int raw_spell = 0;
    int raw_cool = 0;
    int raw_start = 0;
    std::uint32_t raw_now32 = 0;
    std::uint32_t raw_next32 = 0;
    std::uint64_t raw_now64 = 0;
    std::uint64_t raw_next64 = 0;
    float raw_now_f = 0.0f;
    float raw_next_f = 0.0f;
    float raw_ext_now = 0.0f;
};

struct Snapshot {
    std::uint32_t id = 0;
    int camp = 0;
    bool dead = false;
    std::string role_name;
    std::string hero_name;
    bool has_head = false;
    float head_x = 0.0f;
    float head_y = 0.0f;
    bool has_foot = false;
    float foot_x = 0.0f;
    float foot_y = 0.0f;
    int spell_id = 0;
    SkillState spell;
};

struct SnapshotResult {
    bool local_camp_known = false;
    int local_camp = 0;
    std::vector<Snapshot> entities;
};

std::mutex g_mutex;
bool g_resolved = false;
int g_retry = 0;
int g_diag_logs = 0;
int g_cool_logs = 0;
std::string g_status = "CD Spell: waiting for IL2CPP";

app::il2cpp::FieldInfo* g_instance_field = nullptr;
app::il2cpp::FieldInfo* g_camera_field = nullptr;
app::il2cpp::FieldInfo* g_show_cd_field = nullptr;
std::size_t g_show_cd_offset = 0;
std::size_t g_player_dict_offset = 0;
std::size_t g_local_player_offset = 0;
std::size_t g_id_offset = 0;
std::size_t g_camp_offset = 0;
std::size_t g_dead_offset = 0;
std::size_t g_position_offset = 0;
std::size_t g_role_name_offset = 0;
std::size_t g_hero_name_offset = 0;

// Battle-spell id (ShowPlayer.m_iSummonSkillId). Kept separate from the hero
// skill offsets above.
std::size_t g_summon_skill_offset = 0;
std::size_t g_summon_start_skill_offset = 0;
std::size_t g_logic_summon_offset = 0;

app::il2cpp::Class* g_cd_comp_class = nullptr;
app::il2cpp::Class* g_cd_data_class = nullptr;
std::size_t g_dic_cd_offset = 0;
std::size_t g_dic_skill_cnf_offset = 0;
std::size_t g_cd_dict_fallbacks[2] = {0x18, 0x8};
std::size_t g_cd_spell_offset = 0;
std::size_t g_cd_cool_offset = 0;
std::size_t g_cd_original_offset = 0;
std::size_t g_cd_start_offset = 0;
std::size_t g_cd_iscd_offset = 0;

void* g_world_to_screen = nullptr;
void* g_head_pos = nullptr;
void* g_foot_pos = nullptr;

void* g_get_cur_cd = nullptr;
void* g_get_now_time = nullptr;
void* g_get_next_time = nullptr;
void* g_thread_time_now = nullptr;

// Logic-side cooldown chain:
// ShowEntity._logicFighter -> LogicFighter.m_SkillComp
// -> LogicSkillComp.m_CoolDownComp -> CoolDownComp.m_DicCoolInfo
std::size_t g_logic_fighter_offset = 0;
std::size_t g_skill_comp_offset = 0;
std::size_t g_cool_down_comp_offset = 0;
std::size_t g_dic_cool_info_offset = 0;
app::il2cpp::Class* g_logic_fighter_class = nullptr;
app::il2cpp::Class* g_logic_skill_comp_class = nullptr;
app::il2cpp::Class* g_cool_down_comp_class = nullptr;
app::il2cpp::Class* g_cool_down_class = nullptr;
std::size_t g_cd_short_spell_offset = 0;
std::size_t g_cd_short_cool_offset = 0;
std::size_t g_cd_short_start_offset = 0;
void* g_cd_short_now = nullptr;
void* g_cd_short_next = nullptr;
void* g_logic_is_cd_show = nullptr;
void* g_logic_is_cd = nullptr;

std::atomic<bool> g_enabled{false};

// IL2CPP expects calls from a registered thread.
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

app::il2cpp::Class* find_class_any_ns(app::il2cpp::Helpers& helpers,
                                     const char* name) {
    if (app::il2cpp::Class* klass =
            find_class_compat(helpers, "Assembly-CSharp.dll", "", name)) {
        return klass;
    }
    return find_class_compat(helpers, "Assembly-CSharp.dll", "Battle", name);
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
        g_status = "CD Spell: BattleManager/ShowEntity not found";
        return false;
    }

    app::il2cpp::FieldInfo* instance =
        helpers.find_field(battle_manager, "Instance");
    app::il2cpp::FieldInfo* player_dict =
        helpers.find_field(battle_manager, "m_dicPlayerShow");
    if (instance == nullptr || player_dict == nullptr) {
        g_status = "CD Spell: BattleManager fields not found";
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

    // Battle spell (summon skill) id lives on ShowPlayer, not the base
    // ShowEntity the player dictionary exposes as a pointer.
    if (app::il2cpp::Class* show_player =
            find_class_any_ns(helpers, "ShowPlayer")) {
        g_summon_skill_offset =
            field_offset_or_zero(helpers, show_player, "m_iSummonSkillId");
        g_summon_start_skill_offset =
            field_offset_or_zero(helpers, show_player, "m_iSummonStartSkillId");
    }
    if (g_summon_skill_offset == 0) {
        g_summon_skill_offset = 0x97c;
    }
    if (g_summon_start_skill_offset == 0) {
        g_summon_start_skill_offset = 0x984;
    }

    const char* kCdFields[] = {"m_ShowCoolDownComp", "m_UseShowCoolDownComp",
                               "m_CoolDownComp", "m_ShowCDComp", "m_cdComp"};
    for (const char* name : kCdFields) {
        if (app::il2cpp::FieldInfo* field =
                helpers.find_field(show_entity, name)) {
            g_show_cd_field = field;
            g_show_cd_offset = helpers.field_offset(field);
            break;
        }
    }

    const char* kLogicFields[] = {"_logicFighter", "m_LogicFighter",
                                  "logicFighter"};
    for (const char* name : kLogicFields) {
        if (app::il2cpp::FieldInfo* field =
                helpers.find_field(show_entity, name)) {
            g_logic_fighter_offset = helpers.field_offset(field);
            break;
        }
    }
    g_logic_fighter_class = find_class_any_ns(helpers, "LogicFighter");
    if (g_logic_fighter_class != nullptr) {
        g_skill_comp_offset = field_offset_or_zero(
            helpers, g_logic_fighter_class, "m_SkillComp");
        g_logic_summon_offset = field_offset_or_zero(
            helpers, g_logic_fighter_class, "_SummonSkillId");
        if (g_logic_summon_offset == 0) {
            g_logic_summon_offset = field_offset_or_zero(
                helpers, g_logic_fighter_class, "m_SummonSkillId");
        }
    }
    if (g_logic_summon_offset == 0) {
        g_logic_summon_offset = 0xe84;
    }
    g_logic_skill_comp_class = find_class_any_ns(helpers, "LogicSkillComp");
    if (g_logic_skill_comp_class != nullptr) {
        g_cool_down_comp_offset = field_offset_or_zero(
            helpers, g_logic_skill_comp_class, "m_CoolDownComp");
    }
    g_cool_down_class = find_class_any_ns(helpers, "CoolDown");
    if (g_cool_down_class != nullptr) {
        g_cd_short_spell_offset =
            field_offset_or_zero(helpers, g_cool_down_class, "iSpellID");
        g_cd_short_cool_offset =
            field_offset_or_zero(helpers, g_cool_down_class, "uiCoolTime");
        g_cd_short_start_offset =
            field_offset_or_zero(helpers, g_cool_down_class, "uiStartTime");
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(g_cool_down_class, "GetNowTime", 0)) {
            g_cd_short_now = method_pointer(method);
        }
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(g_cool_down_class, "GetNextTime", 0)) {
            g_cd_short_next = method_pointer(method);
        }
    }
    g_cool_down_comp_class = find_class_any_ns(helpers, "CoolDownComp");
    if (g_cool_down_comp_class != nullptr) {
        g_dic_cool_info_offset = field_offset_or_zero(
            helpers, g_cool_down_comp_class, "m_DicCoolInfo");
        if (const app::il2cpp::MethodInfo* method = helpers.find_method(
                g_cool_down_comp_class, "IsCoolDownForShow", 2)) {
            g_logic_is_cd_show = method_pointer(method);
        }
        if (const app::il2cpp::MethodInfo* method = helpers.find_method(
                g_cool_down_comp_class, "IsCoolDown", 2)) {
            g_logic_is_cd = method_pointer(method);
        }
    }

    g_cd_comp_class = find_class_any_ns(helpers, "ShowCoolDownComp");
    g_cd_data_class = find_class_any_ns(helpers, "CoolDownData");

    if (g_cd_comp_class != nullptr) {
        g_dic_cd_offset =
            field_offset_or_zero(helpers, g_cd_comp_class, "_dicCD");
        g_dic_skill_cnf_offset =
            field_offset_or_zero(helpers, g_cd_comp_class, "_dicSkillCnf");
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(g_cd_comp_class, "GetCurCD", 2)) {
            g_get_cur_cd = method_pointer(method);
        }
    }
    if (g_cd_data_class != nullptr) {
        g_cd_spell_offset =
            field_offset_or_zero(helpers, g_cd_data_class, "iSpellID");
        g_cd_cool_offset =
            field_offset_or_zero(helpers, g_cd_data_class, "uiCoolTime");
        g_cd_original_offset = field_offset_or_zero(
            helpers, g_cd_data_class, "originalMaxCdTime");
        g_cd_start_offset =
            field_offset_or_zero(helpers, g_cd_data_class, "uiStartTime");
        g_cd_iscd_offset =
            field_offset_or_zero(helpers, g_cd_data_class, "m_isCoolDown");
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(g_cd_data_class, "GetNowTime", 0)) {
            g_get_now_time = method_pointer(method);
        }
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(g_cd_data_class, "GetNextTime", 0)) {
            g_get_next_time = method_pointer(method);
        }
        if (g_cd_spell_offset == 0) {
            g_cd_spell_offset = 0x0;
        }
        if (g_cd_cool_offset == 0) {
            g_cd_cool_offset = 0x8;
        }
        if (g_cd_original_offset == 0) {
            g_cd_original_offset = 0x10;
        }
        if (g_cd_start_offset == 0) {
            g_cd_start_offset = 0x18;
        }
        if (g_cd_iscd_offset == 0) {
            g_cd_iscd_offset = 0x20;
        }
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
    if (app::il2cpp::Class* thread_time =
            find_class_any_ns(helpers, "ThreadTime")) {
        if (const app::il2cpp::MethodInfo* method =
                helpers.find_method(thread_time, "get_realtimeSinceStartup",
                                    0)) {
            g_thread_time_now = method_pointer(method);
        }
    }
    if (const app::il2cpp::MethodInfo* method =
            helpers.find_method(show_entity, "GetHeadPos", 0)) {
        g_head_pos = method_pointer(method);
    }
    if (const app::il2cpp::MethodInfo* method =
            helpers.find_method(show_entity, "GetFootPos", 0)) {
        g_foot_pos = method_pointer(method);
    }

    g_resolved = true;
    g_status = "CD Spell: Ready";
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

float flip_screen_y(float unity_y) {
    return ImGui::GetIO().DisplaySize.y - unity_y;
}

bool finite_vec3(const Vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
           std::isfinite(value.z);
}

bool usable_screen(const Vec3& value) {
    return finite_vec3(value) && value.z > 0.0f;
}

bool plausible_seconds(float value) {
    return std::isfinite(value) && value >= 0.5f && value <= 300.0f;
}

void* find_cd_entry(void* dictionary, int skill_id, int* out_count,
                    bool* out_valid) {
    *out_valid = false;
    *out_count = 0;
    if (dictionary == nullptr) {
        return nullptr;
    }
    const int count = read_at<int>(dictionary, 0x20, 0);
    void* entries = read_pointer_at(dictionary, 0x18);
    *out_count = count;
    if (count <= 0 || count > 4096 || entries == nullptr) {
        return nullptr;
    }
    *out_valid = true;
    constexpr std::size_t kEntrySize = 0x18;
    const auto* data = static_cast<const std::uint8_t*>(entries) + 0x20;
    for (int i = 0; i < count; ++i) {
        const std::uint8_t* entry =
            data + static_cast<std::size_t>(i) * kEntrySize;
        const int key = read_at<int>(entry, 0x8, 0);
        if (key == skill_id) {
            return read_at<void*>(entry, 0x10, nullptr);
        }
    }
    return nullptr;
}

float external_now_seconds() {
    if (g_thread_time_now == nullptr) {
        return -1.0f;
    }
    using FloatFn = float (*)();
    using U32Fn = std::uint32_t (*)();
    using U64Fn = std::uint64_t (*)();
    const float as_float = reinterpret_cast<FloatFn>(g_thread_time_now)();
    if (std::isfinite(as_float) && as_float > 0.0f && as_float < 1.0e6f) {
        return as_float;
    }
    const std::uint32_t as_u32 =
        reinterpret_cast<U32Fn>(g_thread_time_now)();
    if (as_u32 > 0) {
        return static_cast<float>(as_u32) / 1000.0f;
    }
    const std::uint64_t as_u64 =
        reinterpret_cast<U64Fn>(g_thread_time_now)();
    if (as_u64 > 0) {
        return static_cast<float>(as_u64) / 1000.0f;
    }
    return -1.0f;
}

float remaining_from_cool_data(void* cd, SkillState& state) {
    if (cd == nullptr) {
        return -1.0f;
    }
    state.raw_spell = read_at<std::int32_t>(cd, g_cd_spell_offset, 0);
    state.raw_cool = read_at<std::int32_t>(cd, g_cd_cool_offset, 0);
    state.raw_start = read_at<std::int32_t>(cd, g_cd_start_offset, 0);
    if (g_get_now_time != nullptr) {
        using Fn32 = std::uint32_t (*)(void*);
        using Fn64 = std::uint64_t (*)(void*);
        using FnF = float (*)(void*);
        state.raw_now32 = reinterpret_cast<Fn32>(g_get_now_time)(cd);
        state.raw_now64 = reinterpret_cast<Fn64>(g_get_now_time)(cd);
        state.raw_now_f = reinterpret_cast<FnF>(g_get_now_time)(cd);
    }
    if (g_get_next_time != nullptr) {
        using Fn32 = std::uint32_t (*)(void*);
        using Fn64 = std::uint64_t (*)(void*);
        using FnF = float (*)(void*);
        state.raw_next32 = reinterpret_cast<Fn32>(g_get_next_time)(cd);
        state.raw_next64 = reinterpret_cast<Fn64>(g_get_next_time)(cd);
        state.raw_next_f = reinterpret_cast<FnF>(g_get_next_time)(cd);
    }

    if (state.raw_cool <= 0 || state.raw_start <= 0) {
        return -1.0f;
    }
    std::uint64_t now = state.raw_now64 != 0 ? state.raw_now64
                                             : state.raw_now32;
    if (now == 0) {
        const float ext = external_now_seconds();
        state.raw_ext_now = ext;
        if (ext > 0.0f) {
            const bool ms_guess =
                state.raw_cool > 1000 || state.raw_start > 10000;
            now = ms_guess ? static_cast<std::uint64_t>(ext * 1000.0f)
                           : static_cast<std::uint64_t>(ext);
        }
    }
    if (now == 0) {
        return -1.0f;
    }
    const std::uint32_t cool =
        static_cast<std::uint32_t>(state.raw_cool);
    const std::uint32_t start =
        static_cast<std::uint32_t>(state.raw_start);
    const bool milliseconds =
        cool > 1000 || start > 10000 || now > 10000;
    const std::uint64_t end =
        static_cast<std::uint64_t>(start) + cool;
    if (now >= start && now < end) {
        const std::uint64_t diff = end - now;
        return milliseconds ? static_cast<float>(diff) / 1000.0f
                            : static_cast<float>(diff);
    }
    if (now >= end) {
        return 0.0f;
    }
    return -1.0f;
}

SkillState evaluate_skill(void* comp, void* dictionary, int skill_id) {
    SkillState state;
    state.skill_id = skill_id;
    if (comp == nullptr || skill_id <= 0 || g_cd_data_class == nullptr) {
        return state;
    }
    state.available = true;

    int count = 0;
    bool valid = false;
    void* cd = nullptr;
    if (dictionary != nullptr) {
        cd = find_cd_entry(dictionary, skill_id, &count, &valid);
    }
    if (cd != nullptr) {
        state.entry_found = true;
        state.raw_spell =
            read_at<std::int32_t>(cd, g_cd_spell_offset, 0);
        state.is_cd =
            read_at<std::uint8_t>(cd, g_cd_iscd_offset, 0) != 0;
        const float remaining = remaining_from_cool_data(cd, state);
        if (remaining > 0.0f && remaining <= 300.0f) {
            state.seconds = static_cast<int>(std::ceil(remaining));
            return state;
        }
        if (remaining == 0.0f) {
            state.ready = true;
            return state;
        }
    }

    if (g_get_cur_cd != nullptr) {
        using IntFn = int (*)(void*, int, bool);
        using FloatFn = float (*)(void*, int, bool);
        state.raw_int = reinterpret_cast<IntFn>(g_get_cur_cd)(
            comp, skill_id, false);
        state.raw_float = reinterpret_cast<FloatFn>(g_get_cur_cd)(
            comp, skill_id, false);
        float seconds = -1.0f;
        if (plausible_seconds(state.raw_float)) {
            seconds = state.raw_float;
        } else if (state.raw_int > 0 && state.raw_int <= 300) {
            seconds = static_cast<float>(state.raw_int);
        } else if (state.raw_int > 300 && state.raw_int <= 300000) {
            seconds = static_cast<float>(state.raw_int) / 1000.0f;
        } else if (state.raw_float > 300.0f &&
                   state.raw_float <= 300000.0f) {
            seconds = state.raw_float / 1000.0f;
        }
        if (seconds > 0.0f && seconds <= 300.0f) {
            state.seconds = static_cast<int>(std::ceil(seconds));
            return state;
        }
    }

    if (cd != nullptr) {
        if (!state.is_cd) {
            state.ready = true;
        } else {
            state.unknown = true;
        }
        return state;
    }
    state.ready = true;
    return state;
}

float short_remaining_from_value(void* value, SkillState& state) {
    if (g_cd_short_now == nullptr) {
        return -1.0f;
    }
    using Fn32 = std::uint32_t (*)(void*);
    using Fn64 = std::uint64_t (*)(void*);
    state.raw_now32 = reinterpret_cast<Fn32>(g_cd_short_now)(value);
    state.raw_now64 = reinterpret_cast<Fn64>(g_cd_short_now)(value);
    state.raw_cool = read_at<std::int32_t>(
        value, g_cd_short_cool_offset != 0 ? g_cd_short_cool_offset : 0x8, 0);
    state.raw_start = read_at<std::int32_t>(
        value, g_cd_short_start_offset != 0 ? g_cd_short_start_offset : 0x10,
        0);
    if (state.raw_cool <= 0 || state.raw_start <= 0) {
        return -1.0f;
    }
    std::uint64_t now = state.raw_now64 != 0 ? state.raw_now64
                                             : state.raw_now32;
    if (now == 0) {
        return -1.0f;
    }
    const std::uint32_t cool =
        static_cast<std::uint32_t>(state.raw_cool);
    const std::uint32_t start =
        static_cast<std::uint32_t>(state.raw_start);
    const bool milliseconds =
        cool > 1000 || start > 10000 || now > 10000;
    if (milliseconds) {
        const std::uint64_t end =
            static_cast<std::uint64_t>(start) + cool;
        if (now >= start && now < end) {
            return static_cast<float>(end - now) / 1000.0f;
        }
        if (now >= end) {
            return 0.0f;
        }
    } else {
        const std::uint64_t end =
            static_cast<std::uint64_t>(start) + cool;
        if (now >= start && now < end) {
            return static_cast<float>(end - now);
        }
        if (now >= end) {
            return 0.0f;
        }
    }
    return -1.0f;
}

float method_seconds(void* cd_comp, int skill_id, void* method) {
    if (cd_comp == nullptr || method == nullptr) {
        return -1.0f;
    }
    alignas(16) std::uint64_t buffer[4] = {0, 0, 0, 0};
    using Fn = bool (*)(void*, int, void*);
    (void)reinterpret_cast<Fn>(method)(cd_comp, skill_id,
                                       static_cast<void*>(buffer));
    const int as_int = static_cast<int>(buffer[0]);
    float as_float = 0.0f;
    std::memcpy(&as_float, &buffer[0], sizeof(float));
    const std::uint64_t as_u64 = buffer[0];
    if (plausible_seconds(as_float)) {
        return as_float;
    }
    if (as_int > 0 && as_int <= 300) {
        return static_cast<float>(as_int);
    }
    if (as_int > 300 && as_int <= 300000) {
        return static_cast<float>(as_int) / 1000.0f;
    }
    if (as_u64 > 300 && as_u64 <= 300000) {
        return static_cast<float>(as_u64) / 1000.0f;
    }
    return -1.0f;
}

SkillState evaluate_logic_skill(void* cd_comp, void* dictionary,
                                int skill_id) {
    SkillState state;
    state.skill_id = skill_id;
    state.logic = true;
    if (skill_id <= 0 || (cd_comp == nullptr && dictionary == nullptr)) {
        return state;
    }
    state.available = true;

    if (dictionary != nullptr) {
        int count = 0;
        bool valid = false;
        void* value = find_cd_entry(dictionary, skill_id, &count, &valid);
        if (valid) {
            state.available = true;
            if (value == nullptr) {
                state.ready = true;
                return state;
            }
            state.entry_found = true;
            const int r0 = read_at<std::int32_t>(value, 0x0, 0);
            const int r8 = read_at<std::int32_t>(value, 0x8, 0);
            const int r10 = read_at<std::int32_t>(value, 0x10, 0);
            const int r14 = read_at<std::int32_t>(value, 0x14, 0);
            const int r1c = read_at<std::int32_t>(value, 0x1c, 0);
            const int r20 = read_at<std::int32_t>(value, 0x20, 0);

            if (r10 == skill_id) {
                // CoolDownData layout.
                state.raw_spell = r10;
                state.raw_cool = r14;
                state.raw_start = r1c;
                state.is_cd = r20 != 0;
                // Compute from the stored times first; m_isCoolDown is often
                // 0 on this build even while the skill is still cooling.
                const float remaining = remaining_from_cool_data(value, state);
                if (remaining > 0.0f && remaining <= 300.0f) {
                    state.seconds =
                        static_cast<int>(std::ceil(remaining));
                    return state;
                }
                if (remaining == 0.0f) {
                    state.ready = true;
                    return state;
                }
                if (!state.is_cd) {
                    state.ready = true;
                    return state;
                }
            } else if (r0 == skill_id) {
                // CoolDown layout.
                state.raw_spell = r0;
                state.raw_cool = r8;
                state.raw_start = r10;
                state.is_cd = true;
                const float remaining = short_remaining_from_value(value, state);
                if (remaining > 0.0f && remaining <= 300.0f) {
                    state.seconds =
                        static_cast<int>(std::ceil(remaining));
                    return state;
                }
                if (remaining == 0.0f) {
                    state.ready = true;
                    return state;
                }
            }
        } else {
            // Empty dictionary: fall through to the method helper.
        }
    }

    // Dictionary couldn't decide (empty, unknown layout, or cooling without a
    // usable time). Only here do we trust the game's helper, and only for a
    // plausible seconds value.
    float seconds = method_seconds(cd_comp, skill_id, g_logic_is_cd_show);
    if (seconds < 0.0f) {
        seconds = method_seconds(cd_comp, skill_id, g_logic_is_cd);
    }
    if (seconds > 0.0f && seconds <= 300.0f) {
        state.seconds = static_cast<int>(std::ceil(seconds));
        return state;
    }
    if (state.entry_found) {
        state.unknown = true;
        return state;
    }
    state.ready = true;
    return state;
}

void* resolve_dictionary(void* comp, int* out_count) {
    *out_count = 0;
    std::size_t offsets[3] = {g_dic_cd_offset, g_cd_dict_fallbacks[0],
                             g_cd_dict_fallbacks[1]};
    for (std::size_t offset : offsets) {
        if (offset == 0) {
            continue;
        }
        void* dictionary = read_pointer_at(comp, offset);
        if (dictionary == nullptr) {
            continue;
        }
        const int count = read_at<int>(dictionary, 0x20, 0);
        void* entries = read_pointer_at(dictionary, 0x18);
        if (count >= 0 && count <= 4096 &&
            (count == 0 || entries != nullptr)) {
            *out_count = count;
            return dictionary;
        }
    }
    return nullptr;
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
        snapshot.hero_name =
            read_string(helpers, entity, g_hero_name_offset);

        if (can_project) {
            const Vec3 head = entity_head_world(entity);
            const Vec3 head_projected = project_to_screen(camera, head);
            if (usable_screen(head_projected)) {
                snapshot.head_x = head_projected.x;
                snapshot.head_y = flip_screen_y(head_projected.y);
                snapshot.has_head = true;
            }
            const Vec3 foot = entity_foot_world(entity);
            const Vec3 foot_projected = project_to_screen(camera, foot);
            if (usable_screen(foot_projected)) {
                snapshot.foot_x = foot_projected.x;
                snapshot.foot_y = flip_screen_y(foot_projected.y);
                snapshot.has_foot = true;
            }
        }

        void* comp = g_show_cd_field != nullptr && g_show_cd_offset != 0
                         ? read_pointer_at(entity, g_show_cd_offset)
                         : nullptr;
        int dict_count = 0;
        void* show_dict = resolve_dictionary(comp, &dict_count);
        (void)dict_count;
        void* logic_fighter =
            g_logic_fighter_offset != 0
                ? read_pointer_at(entity, g_logic_fighter_offset)
                : nullptr;
        void* skill_comp =
            logic_fighter != nullptr && g_skill_comp_offset != 0
                ? read_pointer_at(logic_fighter, g_skill_comp_offset)
                : nullptr;
        void* cd_comp =
            skill_comp != nullptr && g_cool_down_comp_offset != 0
                ? read_pointer_at(skill_comp, g_cool_down_comp_offset)
                : nullptr;
        void* logic_dict =
            cd_comp != nullptr && g_dic_cool_info_offset != 0
                ? read_pointer_at(cd_comp, g_dic_cool_info_offset)
                : nullptr;
        int spell_id = 0;
        int summon_start_id = 0;
        if (g_summon_skill_offset != 0) {
            spell_id = read_at<std::int32_t>(entity, g_summon_skill_offset, 0);
        }
        if (g_summon_start_skill_offset != 0) {
            summon_start_id = read_at<std::int32_t>(
                entity, g_summon_start_skill_offset, 0);
        }
        if (spell_id <= 0) {
            spell_id = summon_start_id;
        }
        if (spell_id <= 0 && logic_fighter != nullptr &&
            g_logic_summon_offset != 0) {
            spell_id = read_at<std::int32_t>(
                logic_fighter, g_logic_summon_offset, 0);
        }
        snapshot.spell_id = spell_id;
        if (spell_id > 0) {
            SkillState logic_state;
            if (cd_comp != nullptr || logic_dict != nullptr) {
                logic_state =
                    evaluate_logic_skill(cd_comp, logic_dict, spell_id);
            }
            SkillState show_state;
            if (comp != nullptr) {
                show_state = evaluate_skill(comp, show_dict, spell_id);
            }
            if (logic_state.seconds > 0) {
                snapshot.spell = logic_state;
            } else if (show_state.seconds > 0) {
                snapshot.spell = show_state;
            } else if (logic_state.unknown) {
                snapshot.spell = logic_state;
            } else if (show_state.unknown) {
                snapshot.spell = show_state;
            } else if (logic_state.available) {
                snapshot.spell = logic_state;
            } else {
                snapshot.spell = show_state;
            }

            // The dictionaries usually only carry an entry while the spell is
            // cooling. If they report ready, ask the game directly so the
            // remaining seconds still resolve.
            if (snapshot.spell.ready && cd_comp != nullptr) {
                float seconds =
                    method_seconds(cd_comp, spell_id, g_logic_is_cd_show);
                if (seconds < 0.0f) {
                    seconds =
                        method_seconds(cd_comp, spell_id, g_logic_is_cd);
                }
                if (seconds > 0.0f && seconds <= 300.0f) {
                    snapshot.spell.ready = false;
                    snapshot.spell.unknown = false;
                    snapshot.spell.is_cd = true;
                    snapshot.spell.seconds =
                        static_cast<int>(std::ceil(seconds));
                }
            }

            if (g_diag_logs < 8) {
                ++g_diag_logs;
                app::platform::log_info(
                    kTag,
                    "spell: name='%s' spell_id=%d logic=%d show=%d sec=%d "
                    "ready=%d",
                    snapshot.role_name.c_str(), spell_id,
                    logic_state.entry_found ? 1 : 0,
                    show_state.entry_found ? 1 : 0,
                    snapshot.spell.seconds, snapshot.spell.ready ? 1 : 0);
            }
            if (snapshot.spell.seconds > 0 && g_cool_logs < 16) {
                ++g_cool_logs;
                app::platform::log_info(
                    kTag,
                    "cool: name='%s' spell_id=%d start=%d sec=%d logic=%d "
                    "show=%d iscd=%d",
                    snapshot.role_name.c_str(), spell_id, summon_start_id,
                    snapshot.spell.seconds,
                    logic_state.entry_found ? 1 : 0,
                    show_state.entry_found ? 1 : 0,
                    snapshot.spell.is_cd ? 1 : 0);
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
    g_show_cd_field = nullptr;
    g_world_to_screen = nullptr;
    g_head_pos = nullptr;
    g_foot_pos = nullptr;
    g_get_cur_cd = nullptr;
    g_get_now_time = nullptr;
    g_get_next_time = nullptr;
    g_cd_comp_class = nullptr;
    g_cd_data_class = nullptr;
    g_logic_fighter_class = nullptr;
    g_logic_skill_comp_class = nullptr;
    g_cool_down_comp_class = nullptr;
    g_logic_is_cd_show = nullptr;
    g_logic_is_cd = nullptr;
    g_logic_fighter_offset = 0;
    g_skill_comp_offset = 0;
    g_cool_down_comp_offset = 0;
    g_dic_cool_info_offset = 0;
    g_dic_cd_offset = 0;
    g_dic_skill_cnf_offset = 0;
    g_cd_spell_offset = 0;
    g_cd_cool_offset = 0;
    g_cd_original_offset = 0;
    g_cd_start_offset = 0;
    g_cd_iscd_offset = 0;
    g_hero_name_offset = 0;
    g_summon_skill_offset = 0;
    g_summon_start_skill_offset = 0;
    g_logic_summon_offset = 0;
    g_diag_logs = 0;
    g_cool_logs = 0;
    g_status = "shutdown";
    g_enabled.store(false, std::memory_order_release);
}

bool ready() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_resolved;
}

std::string status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_status;
}

void set_enabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_release);
}

bool enabled() {
    return g_enabled.load(std::memory_order_acquire);
}

void render() {
    if (!g_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!app::il2cpp::api().ready()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status = "CD Spell: waiting for IL2CPP bindings";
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
        if (entity.dead || entity.id == 0) {
            continue;
        }
        if (snapshot.local_camp_known &&
            entity.camp == snapshot.local_camp) {
            continue;
        }
        if (entity.spell_id <= 0 || !entity.spell.available) {
            continue;
        }
        const char* display_name = !entity.hero_name.empty()
                                       ? entity.hero_name.c_str()
                                       : entity.role_name.c_str();
        float indicator_x = 0.0f;
        float indicator_top = 0.0f;
        float bounds_x = 0.0f;
        float bounds_y = 0.0f;
        const bool has_head_pos = entity.has_head &&
                                  std::isfinite(entity.head_x) &&
                                  std::isfinite(entity.head_y);
        const bool has_foot_pos = entity.has_foot &&
                                  std::isfinite(entity.foot_x) &&
                                  std::isfinite(entity.foot_y);
        if (has_head_pos) {
            // Same anchor as the ultimate indicator: above the head, clearing
            // the game's native in-game name tag.
            const float indicator_h =
                std::max(kReadyDotRadius * 2.0f, ImGui::GetFontSize());
            float clearance = kHeadClearanceFallback;
            if (has_foot_pos && entity.foot_y > entity.head_y) {
                const float height = entity.foot_y - entity.head_y;
                if (height > 2.0f) {
                    clearance = std::clamp(
                        height * kHeadNameRatio + indicator_h + kHeadGap,
                        kHeadClearanceMin, kHeadClearanceMax);
                }
            }
            indicator_x = entity.head_x;
            indicator_top = entity.head_y - clearance;
            bounds_x = entity.head_x;
            bounds_y = entity.head_y;
        } else if (has_foot_pos) {
            // Head projection unavailable: anchor under the ESP Hero icon +
            // name, which now renders below the feet.
            const float font_size = ImGui::GetFontSize();
            const float name_left =
                entity.foot_x + kPortraitRadius + kPortraitGap;
            const float name_top =
                (entity.foot_y + kFeetGap + kPortraitRadius) -
                font_size * 0.5f;
            const float name_width =
                display_name != nullptr
                    ? ImGui::CalcTextSize(display_name).x
                    : 0.0f;
            indicator_x = name_left + name_width * 0.5f;
            indicator_top = name_top + font_size + 4.0f;
            bounds_x = entity.foot_x;
            bounds_y = entity.foot_y;
        } else {
            continue;
        }
        // Sit to the left of the ultimate (green) indicator.
        indicator_x -= kSpellOffsetX;
        if (!std::isfinite(indicator_x) || !std::isfinite(indicator_top)) {
            continue;
        }
        if (bounds_x < -kOffscreenMargin || bounds_y < -kOffscreenMargin ||
            bounds_x > display.x + kOffscreenMargin ||
            bounds_y > display.y + kOffscreenMargin) {
            continue;
        }

        const SkillState& state = entity.spell;
        if (state.ready) {
            const ImVec2 dot(indicator_x, indicator_top + kReadyDotRadius);
            draw->AddCircleFilled(dot, kReadyDotRadius, kReadyColor);
            draw->AddCircle(dot, kReadyDotRadius, kReadyRing, 0, 2.0f);
            continue;
        }
        char text[16];
        if (state.unknown) {
            std::snprintf(text, sizeof(text), "?");
        } else {
            std::snprintf(text, sizeof(text), "%d", state.seconds);
        }
        const ImVec2 text_size = ImGui::CalcTextSize(text);
        const float text_x = indicator_x - text_size.x * 0.5f;
        const float text_y = indicator_top;
        draw->AddText(ImVec2(text_x + 1.0f, text_y + 1.0f),
                      IM_COL32(0, 0, 0, 230), text);
        draw->AddText(ImVec2(text_x, text_y),
                      state.unknown ? kUnknownColor : kCoolingColor, text);
    }
}

}  // namespace dv::cdspell
