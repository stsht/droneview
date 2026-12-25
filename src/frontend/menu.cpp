#include "droneview/frontend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include <GLES3/gl3.h>

#include "app/platform/platform.h"
#include "droneview/backend.h"
#include "droneview/line_backend.h"
#include "droneview/heroes_backend.h"
#include "droneview/minimap_backend.h"

#include "backend/soft_keyboard.h"

#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "imgui_console.h"

#include "droidsans_ttf.inc"
#include "icon_rgba.inc"
#include "unixmod_logo_rgba.inc"

namespace dv::frontend {
namespace {

struct TouchEvent {
    float x;
    float y;
    int action;
};

std::atomic<bool> g_initialized{false};
bool g_enabled = false;
constexpr int kFovPresetCount = 2;
constexpr int kNoFovPreset = -1;
int g_fov_index = kNoFovPreset;
constexpr float kFovPresets[kFovPresetCount] = {43.0f, 63.0f};
float g_ui_scale = 1.4f;
float g_font_scale = 1.0f;
constexpr float kFontPixelSize = 18.0f;
constexpr float kFontSizeRatio = 5.0f / 360.0f;
constexpr float kFontSizeOffset = 10.0f;
constexpr float kFontPixelMin = 20.0f;
constexpr float kFontPixelMax = 38.0f;
constexpr float kUiScaleBase = 13.0f;
constexpr float kConsoleWidth = 600.0f;
constexpr float kConsoleLogHeight = 220.0f;
constexpr float kIconDisplaySize = 64.0f;
constexpr float kIconDragThreshold = 4.0f;
constexpr auto kIconLongPressDuration = std::chrono::milliseconds(450);
constexpr float kUnixModLogoDisplayWidth = 142.0f;
constexpr float kUnixModLogoDisplayHeight = 34.0f;
constexpr int kMainMenuItemCount = 1;
constexpr int kEspPlayerItemCount = 10;
constexpr int kEspMonsterItemCount = 5;
bool g_collapsed = true;
bool g_restore_position = false;
float g_restore_x = 0.0f;
float g_restore_y = 0.0f;
bool g_icon_position_valid = false;
float g_icon_x = 40.0f;
float g_icon_y = 40.0f;
bool g_icon_drag_moved = false;
bool g_icon_long_press_opened = false;
std::chrono::steady_clock::time_point g_icon_press_time{};
float g_icon_drag_start_x = 0.0f;
float g_icon_drag_start_y = 0.0f;
float g_icon_window_start_x = 0.0f;
float g_icon_window_start_y = 0.0f;
GLuint g_icon_texture = 0;
GLuint g_unixmod_logo_texture = 0;
std::unique_ptr<ImGuiConsole> g_console;
std::string g_ini_filename = "droneview.ini";
std::string g_log_filename = "droneview_.txt";
ImGuiStyle g_base_style;
// Pre-scaled style, rebuilt only when the display size changes. Avoids a full
// ScaleAllSizes() pass on every rendered frame.
ImGuiStyle g_scaled_style;
bool g_display_configured = false;
// Set by the worker when a match ends; consumed at the top of frame().
std::atomic<bool> g_force_off{false};

std::mutex g_touch_mutex;
std::deque<TouchEvent> g_touch_events;
bool g_touch_active = false;

enum class InputEventType { Character, Key };
struct InputEvent {
    InputEventType type;
    unsigned int codepoint;
    int key;
    bool down;
};
std::mutex g_input_mutex;
std::deque<InputEvent> g_input_events;
std::atomic<bool> g_ctrl{false};
std::atomic<bool> g_shift{false};
std::atomic<bool> g_alt{false};
std::atomic<bool> g_text_input_wanted{false};
std::atomic<bool> g_console_view_active{false};

enum class MenuEventType { Key, Char };
struct MenuEvent {
    MenuEventType type;
    int key;
    unsigned int codepoint;
};
std::mutex g_menu_mutex;
std::deque<MenuEvent> g_menu_events;
std::atomic<bool> g_control_menu_active{false};
int g_control_menu_index = 0;
std::string g_control_menu_status;

std::atomic<bool> g_main_menu_active{false};
int g_main_menu_index = 0;
std::string g_main_menu_status;

std::atomic<bool> g_esp_menu_active{false};
int g_esp_menu_index = 0;
int g_esp_menu_tab = 0;
bool g_esp_player_enabled[kEspPlayerItemCount] = {};
bool g_esp_monster_enabled[kEspMonsterItemCount] = {};
bool g_minimap_enabled = false;
bool g_minimap_flip = false;
bool g_quick_menu_open = false;
bool g_minimap_settings_open = false;
float g_minimap_pos_x = 0.0f;
float g_minimap_pos_y = 0.0f;
float g_minimap_width = 310.0f;
float g_minimap_height = 310.0f;
float g_minimap_icon_size = 10.0f;
bool g_draft_info_enabled = false;

std::mutex g_rect_mutex;
float g_menu_x = 0.0f;
float g_menu_y = 0.0f;
float g_menu_w = 0.0f;
float g_menu_h = 0.0f;
bool g_menu_rect_valid = false;
float g_minimap_settings_x = 0.0f;
float g_minimap_settings_y = 0.0f;
float g_minimap_settings_w = 0.0f;
float g_minimap_settings_h = 0.0f;
bool g_minimap_settings_rect_valid = false;
float g_console_input_x = 0.0f;
float g_console_input_y = 0.0f;
float g_console_input_w = 0.0f;
float g_console_input_h = 0.0f;
bool g_console_input_valid = false;
std::atomic<bool> g_console_focus_request{false};
std::atomic<bool> g_console_blur_request{false};

void rebuild_scaled_style() {
    g_scaled_style = g_base_style;
    g_scaled_style.ScaleAllSizes(g_ui_scale);
    ImGui::GetStyle() = g_scaled_style;
}

void record_menu_rect() {
    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    if (size.x <= 0.0f || size.y <= 0.0f) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_rect_mutex);
    g_menu_x = pos.x;
    g_menu_y = pos.y;
    g_menu_w = size.x;
    g_menu_h = size.y;
    g_menu_rect_valid = true;
}

void record_minimap_settings_rect() {
    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    if (size.x <= 0.0f || size.y <= 0.0f) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_rect_mutex);
    g_minimap_settings_x = pos.x;
    g_minimap_settings_y = pos.y;
    g_minimap_settings_w = size.x;
    g_minimap_settings_h = size.y;
    g_minimap_settings_rect_valid = true;
}

void record_console_input_rect() {
    ImVec2 min;
    ImVec2 max;
    const bool valid = g_console && g_console->GetInputRect(&min, &max);
    std::lock_guard<std::mutex> lock(g_rect_mutex);
    g_console_input_valid = valid;
    if (valid) {
        g_console_input_x = min.x;
        g_console_input_y = min.y;
        g_console_input_w = max.x - min.x;
        g_console_input_h = max.y - min.y;
    }
}

void clear_console_input_rect() {
    std::lock_guard<std::mutex> lock(g_rect_mutex);
    g_console_input_valid = false;
}

bool consume_console_focus_request() {
    return g_console_focus_request.exchange(false, std::memory_order_acq_rel);
}

bool consume_console_blur_request() {
    return g_console_blur_request.exchange(false, std::memory_order_acq_rel);
}

void apply_touch_events() {
    std::deque<TouchEvent> pending;
    {
        std::lock_guard<std::mutex> lock(g_touch_mutex);
        pending.swap(g_touch_events);
    }
    ImGuiIO& io = ImGui::GetIO();
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const TouchEvent& event = pending[i];
        if (event.action == 2 && !g_touch_active) {
            io.MousePos = ImVec2(event.x, event.y);
            continue;
        }
        if (event.action == 0) {
            io.MousePos = ImVec2(event.x, event.y);
            io.MouseDown[0] = true;
            g_touch_active = true;
            if (i + 1 < pending.size()) {
                std::lock_guard<std::mutex> lock(g_touch_mutex);
                for (std::size_t j = pending.size(); j > i + 1; --j) {
                    g_touch_events.push_front(pending[j - 1]);
                }
            }
            break;
        }
        if (event.action == 1 || event.action == 3) {
            io.MousePos = ImVec2(event.x, event.y);
            if (g_touch_active) {
                io.MouseDown[0] = false;
                g_touch_active = false;
            }
            break;
        }
        io.MousePos = ImVec2(event.x, event.y);
    }
}

void apply_key_events() {
    ImGuiIO& io = ImGui::GetIO();
    if (!g_text_input_wanted.load(std::memory_order_relaxed)) {
        g_ctrl.store(false, std::memory_order_relaxed);
        g_shift.store(false, std::memory_order_relaxed);
        g_alt.store(false, std::memory_order_relaxed);
    }
    io.KeyCtrl = g_ctrl.load(std::memory_order_relaxed);
    io.KeyShift = g_shift.load(std::memory_order_relaxed);
    io.KeyAlt = g_alt.load(std::memory_order_relaxed);

    std::deque<InputEvent> pending;
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        pending.swap(g_input_events);
    }

    // Characters before the next key transition are safe to apply together.
    // A single key transition is applied per frame so a quick down/up pair is
    // not collapsed before ImGui observes the press.
    std::size_t next = 0;
    for (; next < pending.size(); ++next) {
        const InputEvent& event = pending[next];
        if (event.type == InputEventType::Character) {
            io.AddInputCharacter(event.codepoint);
            continue;
        }
        const int index = io.KeyMap[event.key];
        if (index >= 0) {
            io.KeysDown[index] = event.down;
        }
        ++next;
        break;
    }
    if (next < pending.size()) {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        for (std::size_t i = pending.size(); i > next; --i) {
            g_input_events.push_front(pending[i - 1]);
        }
    }
}

void create_icon_texture() {
    if (g_icon_texture != 0) {
        return;
    }
    if (kIconRgbaLen != static_cast<unsigned int>(kIconWidth * kIconHeight * 4)) {
        app::platform::log_error("droneview", "icon: invalid RGBA size");
        return;
    }
    glGenTextures(1, &g_icon_texture);
    if (g_icon_texture == 0) {
        app::platform::log_error("droneview", "icon: glGenTextures failed");
        return;
    }
    glBindTexture(GL_TEXTURE_2D, g_icon_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kIconWidth, kIconHeight, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, kIconRgba);
    glBindTexture(GL_TEXTURE_2D, 0);
    app::platform::log_info("droneview", "icon texture created: %dx%d",
                            kIconWidth, kIconHeight);
}

void destroy_icon_texture() {
    if (g_icon_texture != 0) {
        glDeleteTextures(1, &g_icon_texture);
        g_icon_texture = 0;
    }
}

void create_unixmod_logo_texture() {
    if (g_unixmod_logo_texture != 0) {
        return;
    }
    if (kUnixModLogoRgbaLen !=
        static_cast<unsigned int>(kUnixModLogoWidth * kUnixModLogoHeight *
                                  4)) {
        app::platform::log_error("droneview", "logo: invalid RGBA size");
        return;
    }
    glGenTextures(1, &g_unixmod_logo_texture);
    if (g_unixmod_logo_texture == 0) {
        app::platform::log_error("droneview", "logo: glGenTextures failed");
        return;
    }
    glBindTexture(GL_TEXTURE_2D, g_unixmod_logo_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kUnixModLogoWidth,
                 kUnixModLogoHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 kUnixModLogoRgba);
    glBindTexture(GL_TEXTURE_2D, 0);
    app::platform::log_info("droneview",
                            "logo texture created: %dx%d",
                            kUnixModLogoWidth, kUnixModLogoHeight);
}

void destroy_unixmod_logo_texture() {
    if (g_unixmod_logo_texture != 0) {
        glDeleteTextures(1, &g_unixmod_logo_texture);
        g_unixmod_logo_texture = 0;
    }
}

bool control_menu_fov_selected() {
    return g_fov_index >= 0 && g_fov_index < kFovPresetCount;
}

float control_menu_fov_override() {
    return control_menu_fov_selected() ? kFovPresets[g_fov_index] : -1.0f;
}

int control_menu_fov_value() {
    return control_menu_fov_selected()
               ? static_cast<int>(kFovPresets[g_fov_index])
               : -1;
}

void minimize_overlay() {
    if (g_icon_texture == 0) {
        return;
    }
    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    g_icon_x = std::max(0.0f, std::min(pos.x, display.x - kIconDisplaySize));
    g_icon_y = std::max(0.0f, std::min(pos.y, display.y - kIconDisplaySize));
    g_icon_position_valid = true;
    g_quick_menu_open = false;
    g_collapsed = true;
}

std::string trim_ascii(const std::string& value) {
    std::size_t begin = 0;
    while (begin < value.size() &&
           std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

void reset_menu_events() {
    {
        std::lock_guard<std::mutex> lock(g_menu_mutex);
        g_menu_events.clear();
    }
    if (g_console) {
        g_console->DeactivateInput();
    }
}

void switch_to_main_menu() {
    reset_menu_events();
    g_control_menu_active.store(false, std::memory_order_relaxed);
    g_esp_menu_active.store(false, std::memory_order_relaxed);
    g_control_menu_index = 0;
    g_control_menu_status.clear();
    g_quick_menu_open = false;
    g_main_menu_active.store(true, std::memory_order_relaxed);
}

void switch_to_camera_menu() {
    reset_menu_events();
    g_main_menu_active.store(false, std::memory_order_relaxed);
    g_esp_menu_active.store(false, std::memory_order_relaxed);
    g_main_menu_index = 2;
    g_main_menu_status.clear();
    g_control_menu_index = 0;
    g_control_menu_status.clear();
    g_control_menu_active.store(true, std::memory_order_relaxed);
}

void switch_to_esp_menu() {
    reset_menu_events();
    g_main_menu_active.store(false, std::memory_order_relaxed);
    g_control_menu_active.store(false, std::memory_order_relaxed);
    g_main_menu_index = 0;
    g_main_menu_status.clear();
    g_esp_menu_tab = 0;
    g_esp_menu_index = 0;
    g_esp_menu_active.store(true, std::memory_order_relaxed);
}

void activate_control_menu_item(int index) {
    switch (index) {
        case 0:
            g_enabled = !g_enabled;
            g_control_menu_status =
                g_enabled ? "Drone View ON" : "Drone View OFF";
            break;
        case 1:
            g_fov_index = 1;
            g_control_menu_status = "FOV set to 63";
            break;
        case 4:
            g_control_menu_status =
                control_menu_fov_selected()
                    ? "Current FOV: " +
                          std::to_string(control_menu_fov_value())
                    : "Current FOV: game default (no preset selected)";
            break;
        case 5:
            switch_to_main_menu();
            break;
        default:
            break;
    }
}

void activate_main_menu_item(int index) {
    if (index != 0) {
        return;
    }

    // The floating eye is the master toggle for all battlefield overlays.
    const bool enable = !(g_enabled && g_esp_player_enabled[0] &&
                          g_esp_player_enabled[1] && g_minimap_enabled);
    g_enabled = enable;
    g_esp_player_enabled[0] = enable;
    g_esp_player_enabled[1] = enable;
    g_minimap_enabled = enable;
    if (!enable) {
        g_fov_index = kNoFovPreset;
    } else if (!control_menu_fov_selected()) {
        g_fov_index = 1;  // Default FOV when enabling from the eye icon.
    }
    g_main_menu_status.clear();
}

int esp_item_count() {
    return g_esp_menu_tab == 0 ? kEspPlayerItemCount : kEspMonsterItemCount;
}

void activate_esp_menu_item(int index) {
    const int count = esp_item_count();
    if (index == count) {
        switch_to_main_menu();
        return;
    }
    if (index < 0 || index >= count) {
        return;
    }
    if (g_esp_menu_tab == 0) {
        g_esp_player_enabled[index] = !g_esp_player_enabled[index];
    } else {
        g_esp_monster_enabled[index] = !g_esp_monster_enabled[index];
    }
}

enum class MenuIndicator { None, Radio, Toggle };

void draw_menu_row(const char* id_prefix, int index, const char* text,
                   bool selected, MenuIndicator indicator, bool on,
                   int* selected_index, void (*activate)(int)) {
    const float row_height = ImGui::GetTextLineHeight();
    const float font_size = ImGui::GetFontSize();
    const ImVec4 selected_text(240.0f / 255.0f, 248.0f / 255.0f,
                               255.0f / 255.0f, 1.0f);

    // Reserve a small left gutter for consistent row padding; the
    // checkbox/toggle is drawn at the right edge of the row.
    const float marker_width = font_size * 0.9f;
    const float space_width = std::max(1.0f, ImGui::CalcTextSize(" ").x);
    const int spaces = std::max(
        1, static_cast<int>(std::lround(marker_width / space_width)));
    const std::string prefix(static_cast<std::size_t>(spaces), ' ');

    char label[192];
    std::snprintf(label, sizeof(label), "%s%s###%s_%d", prefix.c_str(), text,
                  id_prefix, index);

    const ImVec2 text_pos = ImGui::GetCursorScreenPos();
    const float row_right =
        text_pos.x + ImGui::GetContentRegionAvail().x -
        ImGui::GetStyle().FramePadding.x;
    if (selected) {
        ImGui::PushStyleColor(ImGuiCol_Text, selected_text);
    }
    const bool clicked =
        ImGui::Selectable(label, selected, ImGuiSelectableFlags_None,
                          ImVec2(0.0f, row_height));
    if (selected) {
        ImGui::PopStyleColor();
    }

    const float center_y = text_pos.y + row_height * 0.5f;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 indicator_on_col = ImGui::GetColorU32(ImGuiCol_NavHighlight);
    const ImU32 muted_col =
        ImGui::GetColorU32(ImVec4(0.55f, 0.55f, 0.55f, 1.0f));

    if (indicator == MenuIndicator::Radio) {
        const float radius = std::round(font_size * 0.4f);
        const ImVec2 center(row_right - radius, center_y);
        const float border = std::max(1.5f, font_size * 0.09f);
        draw->AddCircle(center, radius, on ? indicator_on_col : muted_col, 0,
                        border);
        if (on) {
            draw->AddCircleFilled(center, radius * 0.5f, indicator_on_col);
        }
    } else if (indicator == MenuIndicator::Toggle) {
        const float track_h = std::round(font_size * 0.9f);
        const float track_w = std::round(track_h * 2.0f);
        const ImVec2 track_min(row_right - track_w,
                               std::round(center_y - track_h * 0.5f));
        const ImVec2 track_max(track_min.x + track_w, track_min.y + track_h);
        draw->AddRectFilled(track_min, track_max,
                            on ? indicator_on_col
                               : ImGui::GetColorU32(ImGuiCol_FrameBg),
                            track_h * 0.5f);
        const float knob_radius = track_h * 0.5f - 2.0f;
        const float knob_x = on ? track_max.x - track_h * 0.5f
                                : track_min.x + track_h * 0.5f;
        draw->AddCircleFilled(ImVec2(knob_x, center_y), knob_radius,
                              ImGui::GetColorU32(ImGuiCol_Text));
    }

    if (clicked) {
        *selected_index = index;
        activate(index);
    }
}

void process_control_menu_events() {
    std::deque<MenuEvent> events;
    {
        std::lock_guard<std::mutex> lock(g_menu_mutex);
        events.swap(g_menu_events);
    }
    constexpr int kItemCount = 3;
    for (const MenuEvent& event : events) {
        if (!g_control_menu_active.load(std::memory_order_relaxed)) {
            break;
        }
        if (event.type == MenuEventType::Char) {
            const unsigned int c = event.codepoint;
            if (c == 'k' || c == 'K') {
                g_control_menu_index =
                    (g_control_menu_index + kItemCount - 1) % kItemCount;
            } else if (c == 'j' || c == 'J') {
                g_control_menu_index = (g_control_menu_index + 1) % kItemCount;
            } else if (c == 'q' || c == 'Q') {
                minimize_overlay();
            } else if (c == ' ' || c == '\r' || c == '\n') {
                activate_control_menu_item(g_control_menu_index);
            } else if (c >= '0' && c <= '5') {
                g_control_menu_index =
                    c == '0' ? 5 : static_cast<int>(c - '1');
            }
            continue;
        }
        switch (event.key) {
            case ImGuiKey_UpArrow:
                g_control_menu_index =
                    (g_control_menu_index + kItemCount - 1) % kItemCount;
                break;
            case ImGuiKey_DownArrow:
                g_control_menu_index = (g_control_menu_index + 1) % kItemCount;
                break;
            case ImGuiKey_Home:
                g_control_menu_index = 0;
                break;
            case ImGuiKey_End:
                g_control_menu_index = kItemCount - 1;
                break;
            case ImGuiKey_Enter:
            case ImGuiKey_KeyPadEnter:
            case ImGuiKey_Space:
                activate_control_menu_item(g_control_menu_index);
                break;
            case ImGuiKey_Escape:
                switch_to_main_menu();
                break;
            default:
                break;
        }
    }
}

void process_main_menu_events() {
    std::deque<MenuEvent> events;
    {
        std::lock_guard<std::mutex> lock(g_menu_mutex);
        events.swap(g_menu_events);
    }
    for (const MenuEvent& event : events) {
        if (!g_main_menu_active.load(std::memory_order_relaxed)) {
            break;
        }
        if (event.type == MenuEventType::Char) {
            const unsigned int c = event.codepoint;
            if (c == 'k' || c == 'K') {
                g_main_menu_index =
                    (g_main_menu_index + kMainMenuItemCount - 1) %
                    kMainMenuItemCount;
            } else if (c == 'j' || c == 'J') {
                g_main_menu_index =
                    (g_main_menu_index + 1) % kMainMenuItemCount;
            } else if (c == 'q' || c == 'Q') {
                minimize_overlay();
            } else if (c == ' ' || c == '\r' || c == '\n') {
                activate_main_menu_item(g_main_menu_index);
            } else if (c >= '1' &&
                       c < static_cast<unsigned int>('1' + kMainMenuItemCount)) {
                g_main_menu_index = static_cast<int>(c - '1');
            }
            continue;
        }
        switch (event.key) {
            case ImGuiKey_UpArrow:
                g_main_menu_index =
                    (g_main_menu_index + kMainMenuItemCount - 1) %
                    kMainMenuItemCount;
                break;
            case ImGuiKey_DownArrow:
                g_main_menu_index =
                    (g_main_menu_index + 1) % kMainMenuItemCount;
                break;
            case ImGuiKey_Home:
                g_main_menu_index = 0;
                break;
            case ImGuiKey_End:
                g_main_menu_index = kMainMenuItemCount - 1;
                break;
            case ImGuiKey_Enter:
            case ImGuiKey_KeyPadEnter:
            case ImGuiKey_Space:
                activate_main_menu_item(g_main_menu_index);
                break;
            case ImGuiKey_Escape:
                minimize_overlay();
                break;
            default:
                break;
        }
    }
}

void process_esp_menu_events() {
    std::deque<MenuEvent> events;
    {
        std::lock_guard<std::mutex> lock(g_menu_mutex);
        events.swap(g_menu_events);
    }
    const int count = esp_item_count();
    const int total = count + 1;
    if (g_esp_menu_index >= total) {
        g_esp_menu_index = 0;
    }
    for (const MenuEvent& event : events) {
        if (!g_esp_menu_active.load(std::memory_order_relaxed)) {
            break;
        }
        if (event.type == MenuEventType::Char) {
            const unsigned int c = event.codepoint;
            if (c == 'k' || c == 'K') {
                g_esp_menu_index = (g_esp_menu_index + total - 1) % total;
            } else if (c == 'j' || c == 'J') {
                g_esp_menu_index = (g_esp_menu_index + 1) % total;
            } else if (c == 'q' || c == 'Q') {
                minimize_overlay();
            } else if (c == ' ' || c == '\r' || c == '\n') {
                activate_esp_menu_item(g_esp_menu_index);
            } else if (c == '0') {
                g_esp_menu_index = count;
            } else if (c >= '1' && c <= '9') {
                const int item = static_cast<int>(c - '1');
                if (item < count) {
                    g_esp_menu_index = item;
                }
            }
            continue;
        }
        switch (event.key) {
            case ImGuiKey_UpArrow:
                g_esp_menu_index = (g_esp_menu_index + total - 1) % total;
                break;
            case ImGuiKey_DownArrow:
                g_esp_menu_index = (g_esp_menu_index + 1) % total;
                break;
            case ImGuiKey_LeftArrow:
            case ImGuiKey_RightArrow:
                g_esp_menu_tab = g_esp_menu_tab == 0 ? 1 : 0;
                g_esp_menu_index = 0;
                break;
            case ImGuiKey_Home:
                g_esp_menu_index = 0;
                break;
            case ImGuiKey_End:
                g_esp_menu_index = count;
                break;
            case ImGuiKey_Enter:
            case ImGuiKey_KeyPadEnter:
            case ImGuiKey_Space:
                activate_esp_menu_item(g_esp_menu_index);
                break;
            case ImGuiKey_Escape:
                switch_to_main_menu();
                break;
            default:
                break;
        }
    }
}

bool handle_menu_line(const std::string& line) {
    const bool main_active =
        g_main_menu_active.load(std::memory_order_relaxed);
    const bool esp_active =
        g_esp_menu_active.load(std::memory_order_relaxed);
    const bool camera_active =
        g_control_menu_active.load(std::memory_order_relaxed);
    if (!main_active && !esp_active && !camera_active) {
        return false;
    }
    const std::string command = trim_ascii(line);
    if (command.empty()) {
        return false;
    }
    if (command == "q" || command == "Q") {
        minimize_overlay();
        return true;
    }
    if (main_active) {
        if (command.size() == 1 && command[0] >= '1' &&
            command[0] < static_cast<char>('1' + kMainMenuItemCount)) {
            const int item = static_cast<int>(command[0] - '1');
            g_main_menu_index = item;
            activate_main_menu_item(item);
            return true;
        }
        return false;
    }
    if (esp_active) {
        if (command == "0") {
            g_esp_menu_index = esp_item_count();
            activate_esp_menu_item(g_esp_menu_index);
            return true;
        }
        const int count = esp_item_count();
        bool numeric = !command.empty();
        int value = 0;
        for (char ch : command) {
            if (ch < '0' || ch > '9') {
                numeric = false;
                break;
            }
            value = value * 10 + (ch - '0');
        }
        if (numeric && value >= 1 && value <= count) {
            const int item = value - 1;
            g_esp_menu_index = item;
            activate_esp_menu_item(item);
            return true;
        }
        return false;
    }
    if (command == "0") {
        g_control_menu_index = 5;
        activate_control_menu_item(5);
        return true;
    }
    if (command.size() == 1 && command[0] >= '1' && command[0] <= '5') {
        const int item = static_cast<int>(command[0] - '1');
        g_control_menu_index = item;
        activate_control_menu_item(item);
        return true;
    }
    return false;
}

void draw_main_menu();

void draw_control_menu() {
    draw_main_menu();
}

void draw_esp_menu() {
    const ImVec4 accent(0.62f, 0.48f, 1.0f, 1.0f);
    const ImVec4 dim(0.62f, 0.62f, 0.62f, 1.0f);
    const ImVec4 tab_active(0.259f, 0.588f, 0.980f, 0.31f);
    const ImVec4 tab_active_text(0.941f, 0.973f, 1.0f, 1.0f);

    ImGui::TextColored(accent, "ESP");
    

    for (int t = 0; t < 2; ++t) {
        if (t > 0) {
            ImGui::SameLine();
        }
        const bool active_tab = g_esp_menu_tab == t;
        if (active_tab) {
            ImGui::PushStyleColor(ImGuiCol_Button, tab_active);
            ImGui::PushStyleColor(ImGuiCol_Text, tab_active_text);
        }
        if (ImGui::Button(t == 0 ? "ESP Player" : "ESP Monster")) {
            if (g_esp_menu_tab != t) {
                g_esp_menu_tab = t;
                g_esp_menu_index = 0;
            }
        }
        if (active_tab) {
            ImGui::PopStyleColor(2);
        }
    }
    ImGui::Separator();

    static const char* const kPlayerLabels[] = {
        "1. Line",
        "2. Hero",
        "3. Box",
        "4. Name",
        "5. Health",
        "6. Distance",
        "7. Icon",
        "8. Player CD Skill",
        "9. Player CD Spell",
        "10. Player Alert",
    };
    static const char* const kMonsterLabels[] = {
        "1. Monster Name",
        "2. Monster Box",
        "3. Monster Health",
        "4. Monster Hp number",
        "5. Monster Alert",
    };

    const bool player_tab = g_esp_menu_tab == 0;
    const int count = player_tab ? kEspPlayerItemCount : kEspMonsterItemCount;
    const char* const* labels = player_tab ? kPlayerLabels : kMonsterLabels;
    const bool* enabled = player_tab ? g_esp_player_enabled : g_esp_monster_enabled;

    for (int i = 0; i < count; ++i) {
        const bool selected = i == g_esp_menu_index;
        char row_text[160];
        if (enabled[i]) {
            std::snprintf(row_text, sizeof(row_text), "%s ON", labels[i]);
        } else {
            std::snprintf(row_text, sizeof(row_text), "%s", labels[i]);
        }
        draw_menu_row("esp_menu", i, row_text, selected, MenuIndicator::Toggle,
                      enabled[i], &g_esp_menu_index, activate_esp_menu_item);
    }

    draw_menu_row("esp_menu", count, "0. Back to Main Menu",
                  g_esp_menu_index == count, MenuIndicator::None, false,
                  &g_esp_menu_index, activate_esp_menu_item);


}

void draw_quick_menu() {
    const float button_gap = ImGui::GetStyle().ItemSpacing.x;
    const float button_width =
        (ImGui::GetContentRegionAvail().x - button_gap) * 0.5f;

    if (ImGui::Button("FOV 43", ImVec2(button_width, 0.0f))) {
        g_fov_index = 0;
        g_enabled = true;
        g_quick_menu_open = false;
        minimize_overlay();
    }
    ImGui::SameLine();
    if (ImGui::Button("FOV 63", ImVec2(button_width, 0.0f))) {
        g_fov_index = 1;
        g_enabled = true;
        g_quick_menu_open = false;
        minimize_overlay();
    }

    if (ImGui::Button("MM 1", ImVec2(button_width, 0.0f))) {
        g_minimap_pos_x = 0.0f;
        g_minimap_pos_y = 0.0f;
        g_minimap_width = 310.0f;
        g_minimap_height = 310.0f;
        g_quick_menu_open = false;
        minimize_overlay();
    }
    ImGui::SameLine();
    if (ImGui::Button("MM 2", ImVec2(button_width, 0.0f))) {
        g_minimap_pos_x = 90.0f;
        g_minimap_pos_y = 90.0f;
        g_minimap_width = 210.0f;
        g_minimap_height = 210.0f;
        g_quick_menu_open = false;
        minimize_overlay();
    }

    const float action_width =
        (ImGui::GetContentRegionAvail().x - button_gap) * 0.5f;
    if (ImGui::Button("MM Set", ImVec2(action_width, 0.0f))) {
        g_minimap_settings_open = true;
    }
    ImGui::SameLine();
    if (ImGui::Button(g_minimap_flip ? "Flip: ON" : "Flip: OFF",
                      ImVec2(action_width, 0.0f))) {
        g_minimap_flip = !g_minimap_flip;
    }
}

void draw_main_menu() {
    const bool enabled = g_enabled && g_esp_player_enabled[0] &&
                         g_esp_player_enabled[1] && g_minimap_enabled;
    ImGui::Spacing();
    ImGui::TextColored(enabled ? ImVec4(0.22f, 1.0f, 0.08f, 1.0f)
                               : ImVec4(0.96f, 0.96f, 0.96f, 1.0f),
                       "Drone View + Line + Hero + MiniMap: %s",
                       enabled ? "ON" : "OFF");
    ImGui::TextWrapped("Tap the floating eye icon to toggle all overlays. "
                       "Long-press it for quick settings; drag to move it.");
    ImGui::Spacing();
    if (ImGui::Button(g_minimap_enabled ? "Minimap: ON" : "Minimap: OFF")) {
        g_minimap_enabled = !g_minimap_enabled;
    }
}

void draw_minimap_settings_window() {
    if (!g_minimap_settings_open) {
        std::lock_guard<std::mutex> lock(g_rect_mutex);
        g_minimap_settings_rect_valid = false;
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(430.0f, 0.0f), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("MM Set", &g_minimap_settings_open,
                     ImGuiWindowFlags_AlwaysAutoResize)) {
        record_minimap_settings_rect();
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float max_x = std::max(0.0f, display.x);
        const float max_y = std::max(0.0f, display.y);
        ImGui::TextUnformatted("Layout controls");
        ImGui::Separator();
        ImGui::SliderFloat("Position X", &g_minimap_pos_x, 0.0f, max_x, "%.0f");
        ImGui::SliderFloat("Position Y", &g_minimap_pos_y, 0.0f, max_y, "%.0f");
        ImGui::SliderFloat("Size X", &g_minimap_width, 50.0f,
                           std::max(50.0f, display.x), "%.0f");
        ImGui::SliderFloat("Size Y", &g_minimap_height, 50.0f,
                           std::max(50.0f, display.y), "%.0f");
        ImGui::SliderFloat("Hero Icon Size", &g_minimap_icon_size, 8.0f,
                           80.0f, "%.0f");
        ImGui::TextDisabled("Default: X 0 | Y 0 | Width 310 | Height 310 | Icon 10");
    }
    ImGui::End();

    if (!g_minimap_settings_open) {
        std::lock_guard<std::mutex> lock(g_rect_mutex);
        g_minimap_settings_rect_valid = false;
    }
}

void draw_menu() {
    // Never hide the menu behind an icon that could not be created.
    if (g_collapsed && g_icon_texture == 0) {
        g_collapsed = false;
    }

    const bool console_open = !g_collapsed;
    g_console_view_active.store(console_open, std::memory_order_relaxed);

    if (g_collapsed) {
        if (dv::soft_keyboard::visible()) {
            dv::soft_keyboard::hide(nullptr);
        }
        if (g_console) {
            g_console->DeactivateInput();
        }
        {
            std::lock_guard<std::mutex> lock(g_menu_mutex);
            g_menu_events.clear();
        }
        if (!g_icon_position_valid) {
            g_icon_x = 40.0f;
            g_icon_y = 40.0f;
        }
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        g_icon_x = std::max(0.0f, std::min(g_icon_x, display.x - kIconDisplaySize));
        g_icon_y = std::max(0.0f, std::min(g_icon_y, display.y - kIconDisplaySize));

        ImGui::SetNextWindowPos(ImVec2(g_icon_x, g_icon_y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(kIconDisplaySize, kIconDisplaySize),
                                 ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        const ImGuiWindowFlags icon_flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBackground |
            ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::Begin("##droneview_icon", nullptr, icon_flags)) {
            const ImVec2 icon_min = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##droneview_icon_button",
                                   ImVec2(kIconDisplaySize, kIconDisplaySize));
            const ImVec2 icon_max(icon_min.x + kIconDisplaySize,
                                  icon_min.y + kIconDisplaySize);
            const bool features_enabled =
                g_enabled && g_esp_player_enabled[0] &&
                g_esp_player_enabled[1] && g_minimap_enabled;
            const ImU32 icon_tint = features_enabled
                                        ? IM_COL32(57, 255, 20, 255)
                                        : IM_COL32(245, 245, 245, 255);
            ImGui::GetWindowDrawList()->AddImage(
                reinterpret_cast<ImTextureID>(static_cast<intptr_t>(g_icon_texture)),
                icon_min, icon_max, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                icon_tint);
            if (ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }

            if (ImGui::IsItemActivated()) {
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                const ImVec2 window = ImGui::GetWindowPos();
                g_icon_drag_start_x = mouse.x;
                g_icon_drag_start_y = mouse.y;
                g_icon_window_start_x = window.x;
                g_icon_window_start_y = window.y;
                g_icon_drag_moved = false;
                g_icon_long_press_opened = false;
                g_icon_press_time = std::chrono::steady_clock::now();
            }
            if (ImGui::IsItemActive()) {
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                const float dx = mouse.x - g_icon_drag_start_x;
                const float dy = mouse.y - g_icon_drag_start_y;
                if (!g_icon_drag_moved &&
                    (std::fabs(dx) > kIconDragThreshold ||
                     std::fabs(dy) > kIconDragThreshold)) {
                    g_icon_drag_moved = true;
                }
                if (!g_icon_drag_moved && !g_icon_long_press_opened) {
                    const auto held = std::chrono::steady_clock::now() -
                                      g_icon_press_time;
                    const float progress = std::max(
                        0.0f, std::min(
                                  1.0f,
                                  std::chrono::duration<float>(
                                      held).count() /
                                      std::chrono::duration<float>(
                                          kIconLongPressDuration).count()));
                    const ImVec2 center(g_icon_x + kIconDisplaySize * 0.5f,
                                        g_icon_y + kIconDisplaySize * 0.5f);
                    ImDrawList* draw = ImGui::GetWindowDrawList();
                    draw->AddCircle(center, kIconDisplaySize * 0.5f + 3.0f,
                                    IM_COL32(255, 255, 255, 90), 48, 2.5f);
                    if (progress > 0.0f) {
                        draw->PathArcTo(
                            center, kIconDisplaySize * 0.5f + 3.0f,
                            -1.57079632679f,
                            -1.57079632679f + 6.28318530718f * progress, 32);
                        draw->PathStroke(IM_COL32(57, 255, 20, 255), false,
                                         4.0f);
                    }
                    if (held >= kIconLongPressDuration) {
                        g_icon_long_press_opened = true;
                        g_quick_menu_open = true;
                        g_collapsed = false;
                        g_restore_position = true;
                        g_restore_x = g_icon_x;
                        g_restore_y = g_icon_y;
                    }
                }
                if (g_icon_drag_moved) {
                    g_icon_x = g_icon_window_start_x + dx;
                    g_icon_y = g_icon_window_start_y + dy;
                    const ImVec2 drag_display = ImGui::GetIO().DisplaySize;
                    g_icon_x = std::max(
                        0.0f, std::min(g_icon_x, drag_display.x - kIconDisplaySize));
                    g_icon_y = std::max(
                        0.0f, std::min(g_icon_y, drag_display.y - kIconDisplaySize));
                    ImGui::SetWindowPos(ImVec2(g_icon_x, g_icon_y));
                }
            }
            if (ImGui::IsItemDeactivated()) {
                if (!g_icon_drag_moved && !g_icon_long_press_opened) {
                    // A short tap on the floating eye toggles features in place.
                    // It must not expand the menu.
                    activate_main_menu_item(0);
                }
                g_icon_drag_moved = false;
                g_icon_long_press_opened = false;
            }
            record_menu_rect();
            clear_console_input_rect();
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }

    const float max_height = std::max(ImGui::GetIO().DisplaySize.y, 1.0f);
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(kConsoleWidth, 0.0f), ImVec2(kConsoleWidth, max_height));
    if (g_restore_position) {
        ImGui::SetNextWindowPos(ImVec2(g_restore_x, g_restore_y),
                                ImGuiCond_Always);
        g_restore_position = false;
    } else {
        ImGui::SetNextWindowPos(ImVec2(40.0f, 40.0f), ImGuiCond_FirstUseEver);
    }
    // Collapse is handled by the custom title bar, never by ImGui's built-in
    // title-bar state (which is disabled by NoTitleBar).
    ImGui::SetNextWindowCollapsed(false, ImGuiCond_Always);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar |
                             ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_AlwaysAutoResize;

    const char* window_id = "Droneview";
    if (!ImGui::Begin(window_id, nullptr, flags)) {
        ImGui::End();
        return;
    }

    record_menu_rect();

    // Only the arrow minimizes; the title strip remains a drag handle.
    const bool toggle = ImGui::ArrowButton("##droneview_toggle", ImGuiDir_Down);
    ImGui::SameLine();

    const float title_width = ImGui::GetContentRegionAvail().x;
    if (title_width > 0.0f) {
        ImGui::InvisibleButton("##droneview_title_drag",
                               ImVec2(title_width, ImGui::GetFrameHeight()));
        if (ImGui::IsItemActive() &&
            ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            const ImVec2 pos = ImGui::GetWindowPos();
            const ImVec2 delta = ImGui::GetIO().MouseDelta;
            ImGui::SetWindowPos(ImVec2(pos.x + delta.x, pos.y + delta.y));
        }
    }

    if (toggle) {
        minimize_overlay();
    }

    if (!g_collapsed) {
        ImGui::Separator();

        if (g_quick_menu_open) {
            draw_quick_menu();
        } else if (g_main_menu_active.load(std::memory_order_relaxed)) {
            draw_main_menu();
        } else if (g_control_menu_active.load(std::memory_order_relaxed)) {
            draw_control_menu();
        } else if (g_esp_menu_active.load(std::memory_order_relaxed)) {
            draw_esp_menu();
        } else {
            draw_main_menu();
        }
    }

    ImGui::End();
    clear_console_input_rect();
    draw_minimap_settings_window();
}

void configure_ui_for_display(int width, int height) {
    const float min_dim = static_cast<float>(std::min(width, height));
    float pixel_size =
        std::round(min_dim * kFontSizeRatio + kFontSizeOffset);
    pixel_size = std::max(kFontPixelMin, std::min(pixel_size, kFontPixelMax));
    g_ui_scale = pixel_size / kUiScaleBase;
    g_font_scale = g_ui_scale;
    g_display_configured = true;
    rebuild_scaled_style();
    app::platform::log_info(
        "droneview",
        "UI scale: %.2f (display %dx%d)",
        g_ui_scale, width, height);
}

}  // namespace

bool initialize(const char* ini_filename, const char* log_filename) {
    if (g_initialized.load(std::memory_order_acquire)) {
        return true;
    }
    if (ini_filename != nullptr && *ini_filename != '\0') {
        g_ini_filename = ini_filename;
    }
    if (log_filename != nullptr && *log_filename != '\0') {
        g_log_filename = log_filename;
    }

    // Start from the fixed fallback; the first real surface size replaces it
    // with a display-derived, crisply rasterized font.
    g_ui_scale = 1.4f;
    g_font_scale = 1.0f;
    g_display_configured = false;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = g_ini_filename.c_str();
    io.LogFilename = g_log_filename.c_str();
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = 1.0f / 60.0f;

    // Map the keys used by InputText to our own KeysDown indices. No platform
    // keyboard backend exists for this overlay, so the index values are ours.
    io.KeyMap[ImGuiKey_Tab] = 1;
    io.KeyMap[ImGuiKey_LeftArrow] = 2;
    io.KeyMap[ImGuiKey_RightArrow] = 3;
    io.KeyMap[ImGuiKey_UpArrow] = 4;
    io.KeyMap[ImGuiKey_DownArrow] = 5;
    io.KeyMap[ImGuiKey_PageUp] = 6;
    io.KeyMap[ImGuiKey_PageDown] = 7;
    io.KeyMap[ImGuiKey_Home] = 8;
    io.KeyMap[ImGuiKey_End] = 9;
    io.KeyMap[ImGuiKey_Insert] = 10;
    io.KeyMap[ImGuiKey_Delete] = 11;
    io.KeyMap[ImGuiKey_Backspace] = 12;
    io.KeyMap[ImGuiKey_Space] = 13;
    io.KeyMap[ImGuiKey_Enter] = 14;
    io.KeyMap[ImGuiKey_Escape] = 15;
    io.KeyMap[ImGuiKey_KeyPadEnter] = 16;
    io.KeyMap[ImGuiKey_A] = 17;
    io.KeyMap[ImGuiKey_C] = 18;
    io.KeyMap[ImGuiKey_V] = 19;
    io.KeyMap[ImGuiKey_X] = 20;
    io.KeyMap[ImGuiKey_Z] = 21;
    io.KeyMap[ImGuiKey_Y] = 22;

    ImGui::StyleColorsDark();
    g_base_style = ImGui::GetStyle();
    ImVec4* colors = g_base_style.Colors;
    colors[ImGuiCol_Text]                  = ImVec4(0.91f, 0.95f, 0.98f, 1.00f);
    colors[ImGuiCol_TextDisabled]          = ImVec4(0.48f, 0.57f, 0.64f, 1.00f);
    colors[ImGuiCol_WindowBg]              = ImVec4(0.035f, 0.055f, 0.075f, 0.985f);
    colors[ImGuiCol_ChildBg]                = ImVec4(0.045f, 0.070f, 0.092f, 0.96f);
    colors[ImGuiCol_PopupBg]                = ImVec4(0.045f, 0.065f, 0.085f, 0.98f);
    colors[ImGuiCol_Border]                 = ImVec4(0.13f, 0.25f, 0.31f, 0.85f);
    colors[ImGuiCol_BorderShadow]           = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_FrameBg]                = ImVec4(0.09f, 0.14f, 0.17f, 1.00f);
    colors[ImGuiCol_FrameBgHovered]         = ImVec4(0.10f, 0.27f, 0.31f, 1.00f);
    colors[ImGuiCol_FrameBgActive]          = ImVec4(0.08f, 0.35f, 0.39f, 1.00f);
    colors[ImGuiCol_TitleBg]                = ImVec4(0.025f, 0.045f, 0.062f, 1.00f);
    colors[ImGuiCol_TitleBgActive]          = ImVec4(0.045f, 0.105f, 0.13f, 1.00f);
    colors[ImGuiCol_TitleBgCollapsed]       = ImVec4(0.025f, 0.045f, 0.062f, 0.80f);
    colors[ImGuiCol_MenuBarBg]              = ImVec4(0.055f, 0.085f, 0.105f, 1.00f);
    colors[ImGuiCol_ScrollbarBg]            = ImVec4(0.025f, 0.045f, 0.060f, 0.70f);
    colors[ImGuiCol_ScrollbarGrab]          = ImVec4(0.15f, 0.28f, 0.33f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabHovered]   = ImVec4(0.18f, 0.43f, 0.47f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabActive]    = ImVec4(0.12f, 0.62f, 0.64f, 1.00f);
    colors[ImGuiCol_CheckMark]              = ImVec4(0.25f, 0.91f, 0.83f, 1.00f);
    colors[ImGuiCol_SliderGrab]             = ImVec4(0.17f, 0.69f, 0.70f, 1.00f);
    colors[ImGuiCol_SliderGrabActive]       = ImVec4(0.25f, 0.91f, 0.83f, 1.00f);
    colors[ImGuiCol_Button]                 = ImVec4(0.08f, 0.19f, 0.23f, 1.00f);
    colors[ImGuiCol_ButtonHovered]          = ImVec4(0.10f, 0.36f, 0.39f, 1.00f);
    colors[ImGuiCol_ButtonActive]           = ImVec4(0.08f, 0.48f, 0.49f, 1.00f);
    colors[ImGuiCol_Header]                 = ImVec4(0.08f, 0.22f, 0.26f, 1.00f);
    colors[ImGuiCol_HeaderHovered]          = ImVec4(0.10f, 0.34f, 0.38f, 1.00f);
    colors[ImGuiCol_HeaderActive]           = ImVec4(0.08f, 0.46f, 0.48f, 1.00f);
    colors[ImGuiCol_Separator]               = ImVec4(0.13f, 0.25f, 0.31f, 0.85f);
    colors[ImGuiCol_SeparatorHovered]        = ImVec4(0.18f, 0.57f, 0.59f, 1.00f);
    colors[ImGuiCol_SeparatorActive]         = ImVec4(0.25f, 0.91f, 0.83f, 1.00f);
    colors[ImGuiCol_ResizeGrip]              = ImVec4(0.12f, 0.45f, 0.48f, 0.30f);
    colors[ImGuiCol_ResizeGripHovered]       = ImVec4(0.15f, 0.68f, 0.68f, 0.75f);
    colors[ImGuiCol_ResizeGripActive]        = ImVec4(0.25f, 0.91f, 0.83f, 1.00f);
    colors[ImGuiCol_NavHighlight]            = ImVec4(0.25f, 0.91f, 0.83f, 1.00f);
    colors[ImGuiCol_NavWindowingHighlight]   = ImVec4(0.85f, 0.95f, 0.98f, 0.70f);
    colors[ImGuiCol_NavWindowingDimBg]       = ImVec4(0.02f, 0.04f, 0.05f, 0.55f);
    colors[ImGuiCol_ModalWindowDimBg]        = ImVec4(0.02f, 0.04f, 0.05f, 0.65f);
    g_base_style.WindowRounding = 12.0f;
    g_base_style.ChildRounding = 9.0f;
    g_base_style.FrameRounding = 7.0f;
    g_base_style.PopupRounding = 8.0f;
    g_base_style.ScrollbarRounding = 9.0f;
    g_base_style.GrabRounding = 7.0f;
    g_base_style.WindowBorderSize = 1.0f;
    g_base_style.FrameBorderSize = 0.0f;
    g_base_style.WindowPadding = ImVec2(14.0f, 13.0f);
    g_base_style.FramePadding = ImVec2(10.0f, 7.0f);
    g_base_style.ItemSpacing = ImVec2(8.0f, 10.0f);
    g_base_style.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    rebuild_scaled_style();

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    font_config.OversampleH = 2;
    font_config.OversampleV = 2;
    font_config.PixelSnapH = true;
    ImFont* font = io.Fonts->AddFontFromMemoryTTF(
        const_cast<unsigned char*>(kDroidSansTtf),
        static_cast<int>(kDroidSansTtf_len), kFontPixelSize, &font_config,
        io.Fonts->GetGlyphRangesDefault());
    if (font != nullptr) {
        io.FontDefault = font;
        g_font_scale = 1.0f;
        app::platform::log_info("droneview",
                                "UI font: embedded DroidSans @ %.0fpx",
                                kFontPixelSize);
    } else {
        io.Fonts->AddFontDefault();
        g_font_scale = g_ui_scale;
        app::platform::log_error(
            "droneview", "UI font: embedded DroidSans failed; using default");
    }
    io.FontGlobalScale = g_font_scale;

    if (!io.Fonts->Build()) {
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplOpenGL3_Init("#version 300 es")) {
        ImGui::DestroyContext();
        return false;
    }

    create_icon_texture();
    create_unixmod_logo_texture();

    g_console = std::make_unique<ImGuiConsole>("Drone Console", 256);
    g_console->SetInputHint("");
    g_console->SetLineHandler(handle_menu_line);
    g_console->System().RegisterCommand(
        "status", "Show the drone view backend status", []() {
            g_console->System().Log(csys::INFO)
                << dv::backend::status() << csys::endl;
        });
    g_console->System().RegisterCommand(
        "enable", "Enable or disable drone view (0 or 1)",
        [](int value) { g_enabled = value != 0; },
        csys::Arg<int>("0_or_1"));
    g_console->System().RegisterCommand(
        "fov", "Set the FOV preset (63)",
        [](int fov) {
            if (fov == 63) {
                g_fov_index = 0;
                g_enabled = true;
            } else {
                g_console->System().Log(csys::ERROR)
                    << "fov: expected 63" << csys::endl;
            }
        },
        csys::Arg<int>("fov"));
    g_console->System().RegisterCommand(
        "main", "Open the main menu", []() { switch_to_main_menu(); });
    g_console->System().RegisterCommand(
        "drone", "Return to the simplified quick controls", []() {
            switch_to_main_menu();
        });
    g_console->System().Log(csys::INFO)
        << "UnixMod menu ready. Type 'help' for commands." << csys::endl;
    // Start with the main menu as the primary interface.
    switch_to_main_menu();

    g_initialized.store(true, std::memory_order_release);
    return true;
}

bool initialized() {
    return g_initialized.load(std::memory_order_acquire);
}

bool menu_expanded() {
    return g_initialized.load(std::memory_order_acquire) && !g_collapsed;
}

void set_display_size(int width, int height) {
    if (!g_initialized.load(std::memory_order_acquire)) {
        return;
    }
    if (width > 0 && height > 0) {
        ImGui::GetIO().DisplaySize =
            ImVec2(static_cast<float>(width), static_cast<float>(height));
        if (!g_display_configured) {
            configure_ui_for_display(width, height);
        }
    }
}

void frame() {
    if (!g_initialized.load(std::memory_order_acquire)) {
        return;
    }

    // A match just ended: drop every overlay before the scoreboard scene is
    // torn down. dv::backend::apply() at the end of this frame then reports
    // the disabled state, so the worker restores the original FOV and stops
    // touching the camera.
    if (g_force_off.exchange(false, std::memory_order_acq_rel)) {
        g_enabled = false;
        g_esp_player_enabled[0] = false;
        g_esp_player_enabled[1] = false;
        g_minimap_enabled = false;
        g_fov_index = kNoFovPreset;
        g_quick_menu_open = false;
        g_minimap_settings_open = false;
        g_collapsed = true;
        reset_menu_events();
    }

    ImGuiIO& io = ImGui::GetIO();
    ImGui_ImplOpenGL3_NewFrame();
    io.FontGlobalScale = g_font_scale;
    // Pre-scaled once per display change instead of per frame.
    ImGui::GetStyle() = g_scaled_style;
    dv::soft_keyboard::poll();
    apply_touch_events();
    apply_key_events();
    ImGui::NewFrame();
    draw_menu();
    // ESP menu toggles drive the independent Line and Hero overlays.
    dv::line::set_line_enabled(g_esp_player_enabled[0]);
    dv::line::render();
    dv::heroes::set_heroes_enabled(g_esp_player_enabled[1]);
    dv::heroes::render();
    dv::minimap::set_enabled(g_minimap_enabled);
    dv::minimap::set_position(g_minimap_pos_x, g_minimap_pos_y);
    dv::minimap::set_size(g_minimap_width, g_minimap_height);
    dv::minimap::set_icon_size(g_minimap_icon_size);
    dv::minimap::set_flip(g_minimap_flip);
    dv::minimap::render();
    ImGui::Render();
    g_text_input_wanted.store(io.WantTextInput, std::memory_order_relaxed);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    // Apply the UI state after rendering so the menu stays responsive even if
    // the game is still resolving IL2CPP bindings. A non-positive FOV means no
    // preset is selected, so the game keeps its original field of view.
    dv::backend::apply(g_enabled, control_menu_fov_override());
}

void shutdown() {
    if (!g_initialized.load(std::memory_order_acquire)) {
        return;
    }
    dv::line::shutdown();
    dv::heroes::shutdown();
    dv::minimap::shutdown();
    dv::soft_keyboard::destroy();
    destroy_icon_texture();
    destroy_unixmod_logo_texture();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui::DestroyContext();
    g_console.reset();
    g_initialized.store(false, std::memory_order_release);
    g_force_off.store(false, std::memory_order_relaxed);
    g_text_input_wanted.store(false, std::memory_order_relaxed);
    g_console_view_active.store(false, std::memory_order_relaxed);
    g_main_menu_active.store(false, std::memory_order_relaxed);
    g_main_menu_index = 0;
    g_main_menu_status.clear();
    g_esp_menu_active.store(false, std::memory_order_relaxed);
    g_esp_menu_index = 0;
    g_esp_menu_tab = 0;
    for (bool& enabled : g_esp_player_enabled) {
        enabled = false;
    }
    for (bool& enabled : g_esp_monster_enabled) {
        enabled = false;
    }
    g_minimap_enabled = false;
    g_minimap_settings_open = false;
    g_minimap_settings_rect_valid = false;
    g_draft_info_enabled = false;
    g_control_menu_active.store(false, std::memory_order_relaxed);
    g_control_menu_index = 0;
    g_control_menu_status.clear();
    {
        std::lock_guard<std::mutex> lock(g_menu_mutex);
        g_menu_events.clear();
    }
    g_ctrl.store(false, std::memory_order_relaxed);
    g_shift.store(false, std::memory_order_relaxed);
    g_alt.store(false, std::memory_order_relaxed);
    g_touch_active = false;
    {
        std::lock_guard<std::mutex> lock(g_touch_mutex);
        g_touch_events.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        g_input_events.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_rect_mutex);
        g_menu_rect_valid = false;
        g_console_input_valid = false;
    }
    g_console_focus_request.store(false, std::memory_order_relaxed);
    g_console_blur_request.store(false, std::memory_order_relaxed);
    g_display_configured = false;
}

void reset_for_context_loss() {
    if (!g_initialized.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    dv::soft_keyboard::destroy();
    dv::heroes::reset_for_context_loss();
    dv::minimap::reset_for_context_loss();
    // The old EGL context is gone, so GL deletion is invalid here. The
    // backend's GL objects leak with that context; this is safer than issuing
    // GL calls in the new context.
    g_icon_texture = 0;
    g_unixmod_logo_texture = 0;
    ImGui::DestroyContext();
    g_console.reset();
    g_touch_active = false;
    g_force_off.store(false, std::memory_order_relaxed);
    g_text_input_wanted.store(false, std::memory_order_relaxed);
    g_console_view_active.store(false, std::memory_order_relaxed);
    g_main_menu_active.store(false, std::memory_order_relaxed);
    g_main_menu_index = 0;
    g_main_menu_status.clear();
    g_esp_menu_active.store(false, std::memory_order_relaxed);
    g_esp_menu_index = 0;
    g_esp_menu_tab = 0;
    for (bool& enabled : g_esp_player_enabled) {
        enabled = false;
    }
    for (bool& enabled : g_esp_monster_enabled) {
        enabled = false;
    }
    g_minimap_enabled = false;
    g_minimap_settings_open = false;
    g_minimap_settings_rect_valid = false;
    g_draft_info_enabled = false;
    g_control_menu_active.store(false, std::memory_order_relaxed);
    g_control_menu_index = 0;
    g_control_menu_status.clear();
    {
        std::lock_guard<std::mutex> lock(g_menu_mutex);
        g_menu_events.clear();
    }
    g_ctrl.store(false, std::memory_order_relaxed);
    g_shift.store(false, std::memory_order_relaxed);
    g_alt.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_touch_mutex);
        g_touch_events.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        g_input_events.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_rect_mutex);
        g_menu_rect_valid = false;
        g_console_input_valid = false;
    }
    g_console_focus_request.store(false, std::memory_order_relaxed);
    g_console_blur_request.store(false, std::memory_order_relaxed);
    g_display_configured = false;
}

void request_overlays_off() {
    g_force_off.store(true, std::memory_order_release);
}

bool touch_captures(float x, float y) {
    std::lock_guard<std::mutex> lock(g_rect_mutex);
    const bool in_main = g_menu_rect_valid && x >= g_menu_x &&
                         y >= g_menu_y && x <= g_menu_x + g_menu_w &&
                         y <= g_menu_y + g_menu_h;
    const bool in_minimap = g_minimap_settings_rect_valid &&
                            x >= g_minimap_settings_x &&
                            y >= g_minimap_settings_y &&
                            x <= g_minimap_settings_x + g_minimap_settings_w &&
                            y <= g_minimap_settings_y + g_minimap_settings_h;
    return in_main || in_minimap;
}

void queue_touch(float x, float y, int action) {
    std::lock_guard<std::mutex> lock(g_touch_mutex);
    if (action == 2 && !g_touch_events.empty() &&
        g_touch_events.back().action == 2) {
        g_touch_events.back().x = x;
        g_touch_events.back().y = y;
        return;
    }
    if (g_touch_events.size() < 32) {
        g_touch_events.push_back(TouchEvent{x, y, action});
    }
}

bool console_input_hit(float x, float y) {
    std::lock_guard<std::mutex> lock(g_rect_mutex);
    return g_console_input_valid && x >= g_console_input_x &&
           y >= g_console_input_y &&
           x <= g_console_input_x + g_console_input_w &&
           y <= g_console_input_y + g_console_input_h;
}

bool console_view_active() {
    return g_console_view_active.load(std::memory_order_relaxed);
}

void request_console_input_focus() {
    g_console_focus_request.store(true, std::memory_order_release);
}

void request_console_input_blur() {
    g_console_blur_request.store(true, std::memory_order_release);
}

bool text_input_wanted() {
    return g_text_input_wanted.load(std::memory_order_relaxed);
}

bool menu_active() {
    return g_main_menu_active.load(std::memory_order_relaxed) ||
           g_control_menu_active.load(std::memory_order_relaxed) ||
           g_esp_menu_active.load(std::memory_order_relaxed);
}

void queue_menu_key(int imgui_key) {
    if (imgui_key < 0 || imgui_key >= ImGuiKey_COUNT) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_menu_mutex);
    if (g_menu_events.size() < 64) {
        g_menu_events.push_back(MenuEvent{MenuEventType::Key, imgui_key, 0});
    }
}

void queue_menu_char(unsigned int codepoint) {
    if (codepoint == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_menu_mutex);
    if (g_menu_events.size() < 128) {
        g_menu_events.push_back(
            MenuEvent{MenuEventType::Char, 0, codepoint});
    }
}

void queue_character(unsigned int codepoint) {
    if (codepoint == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_input_mutex);
    if (g_input_events.size() < 512) {
        g_input_events.push_back(
            InputEvent{InputEventType::Character, codepoint, 0, false});
    }
}

void queue_key(int imgui_key, bool down) {
    if (imgui_key < 0 || imgui_key >= ImGuiKey_COUNT) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_input_mutex);
    if (g_input_events.size() < 512) {
        g_input_events.push_back(
            InputEvent{InputEventType::Key, 0, imgui_key, down});
    }
}

void set_modifiers(bool ctrl, bool shift, bool alt) {
    g_ctrl.store(ctrl, std::memory_order_relaxed);
    g_shift.store(shift, std::memory_order_relaxed);
    g_alt.store(alt, std::memory_order_relaxed);
}

}  // namespace dv::frontend
