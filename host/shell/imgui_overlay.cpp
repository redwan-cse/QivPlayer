// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/imgui_overlay.hpp"

#include "app/gms_installer.hpp"
#include "devices/qiv_gnss_location.hpp"
#include "gfx/gfx_backend_choice.hpp"
#include "shell/fluent_icons.hpp"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

namespace qiv::shell {

namespace {

double bytes_to_mib(uint64_t bytes) noexcept {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

std::string wide_to_utf8(const std::wstring& wstr) {
    if (wstr.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

bool contains_case_insensitive(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != haystack.end();
}

void copy_str_to_buf(char* dst, size_t dst_size, std::string_view src) {
    if (dst == nullptr || dst_size == 0u) {
        return;
    }
    const size_t n = std::min(src.size(), dst_size - 1u);
    if (n > 0u) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

void populate_draft_from_card_impl(HudSettingsDraft& draft, const HudInstanceCard& card) {
    draft.instance_id = card.id;
    draft.display_name = card.display_name;
    draft.profile_name = card.profile_name;
    draft.vcpus = card.vcpus;
    draft.ram_mb = card.ram_mb;
    draft.storage_gb = std::max(card.storage_gb, card.min_storage_gb);
    draft.min_storage_gb = std::max(2u, card.min_storage_gb);
    draft.storage_allocated_bytes = card.storage_allocated_bytes;
    draft.shader_cache_max_mb = card.shader_cache_max_mb;
    draft.prefer_discrete_gpu = card.prefer_discrete_gpu;
    draft.smart_memory_opt = card.smart_memory_opt;
    draft.width = card.width;
    draft.height = card.height;
    draft.dpi = card.dpi;
    draft.auto_dpi = card.auto_dpi;
    draft.refresh_hz = card.refresh_hz;
    draft.max_fps = card.max_fps;
    draft.show_fps_overlay = card.show_fps_overlay;
    draft.idle_fps_reduction_enabled = card.idle_fps_reduction_enabled;
    draft.idle_fps_limit = card.idle_fps_limit;
    draft.remember_window_geometry = card.remember_window_geometry;
    draft.custom_cursor = card.custom_cursor;
    draft.adb_port = card.adb_port;
    draft.adb_enabled = card.adb_enabled;
    draft.gfx_backend = card.gfx_backend.empty() ? "auto" : card.gfx_backend;
    draft.audio_enabled = card.audio_enabled;
    draft.audio_auto_mute_minimized = card.audio_auto_mute_minimized;
    draft.audio_disabled = card.audio_disabled;
    draft.audio_output_device_id = card.audio_output_device_id.empty() ? "default" : card.audio_output_device_id;
    draft.audio_input_device_id = card.audio_input_device_id.empty() ? "default" : card.audio_input_device_id;
    draft.camera_source = card.camera_source.empty() ? "auto_webcam" : card.camera_source;
    draft.camera_media_path = card.camera_media_path;
    draft.gnss_mode = (card.gnss_mode == "gpx") ? "gpx" : "fixed";
    draft.gnss_preset_id = card.gnss_preset_id.empty() ? "san_francisco" : card.gnss_preset_id;
    draft.gnss_latitude = card.gnss_latitude;
    draft.gnss_longitude = card.gnss_longitude;
    draft.gnss_altitude_m = card.gnss_altitude_m;
    draft.gnss_gpx_path = card.gnss_gpx_path;
    draft.gnss_gpx_speed_mps = card.gnss_gpx_speed_mps;
    draft.gnss_gpx_loop = card.gnss_gpx_loop;
    draft.gnss_use_ip_center = card.gnss_use_ip_center;
    draft.vsync = card.vsync;
    draft.show_right_dock = card.show_right_dock;
    draft.always_on_top = card.always_on_top;
    draft.net_mode = card.net_mode;
    draft.wifi_ssid = card.wifi_ssid;
    draft.carrier_name = card.carrier_name;
    draft.carrier_mcc_mnc = card.carrier_mcc_mnc;
    draft.imei = card.imei;
    draft.phone_number = card.phone_number.empty() ? "+15550100123" : card.phone_number;
    const qiv::app::DeviceIdentity dev = qiv::app::normalize_device_identity(qiv::app::DeviceIdentity{
        card.model_preset_id, card.device_brand, card.device_manufacturer, card.device_model, card.device_code});
    draft.model_preset_id = dev.preset_id;
    draft.device_brand = dev.brand;
    draft.device_manufacturer = dev.manufacturer;
    draft.device_model = dev.model;
    draft.device_code = dev.device_code;
    const qiv::app::GpuIdentity gpu = qiv::app::normalize_gpu_identity(
        qiv::app::GpuIdentity{card.gpu_preset_id, card.gpu_vendor, card.gpu_renderer});
    draft.gpu_preset_id = gpu.preset_id;
    draft.gpu_vendor = gpu.vendor;
    draft.gpu_renderer = gpu.renderer;
    draft.identity_overrides_enabled =
        card.identity_overrides_enabled &&
        qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
    draft.gms_enabled = card.gms_enabled;
    draft.gms_ever_booted = card.gms_ever_booted;
    draft.dirty = false;
}

bool case_insensitive_less(std::string_view a, std::string_view b) noexcept {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0u; i < n; ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb) {
            return ca < cb;
        }
    }
    return a.size() < b.size();
}

bool ghost_icon_button(
    const char* label,
    bool active_highlight,
    bool dark_theme,
    const ImVec2& size = ImVec2(0.0f, 28.0f)) {
    const ImVec4 idle_bg = active_highlight
                               ? ImVec4(0.15f, 0.39f, 0.92f, dark_theme ? 0.36f : 0.16f)
                               : ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    const ImVec4 hover_bg = active_highlight
                                ? ImVec4(0.15f, 0.39f, 0.92f, dark_theme ? 0.50f : 0.24f)
                                : (dark_theme ? ImVec4(0.24f, 0.27f, 0.33f, 0.78f)
                                              : ImVec4(0.89f, 0.92f, 0.96f, 0.92f));
    const ImVec4 active_bg = dark_theme ? ImVec4(0.20f, 0.36f, 0.72f, 0.90f)
                                        : ImVec4(0.82f, 0.88f, 0.97f, 1.00f);
    const ImVec4 txt_col = active_highlight
                               ? (dark_theme ? ImVec4(0.58f, 0.80f, 1.00f, 1.00f)
                                             : ImVec4(0.11f, 0.33f, 0.84f, 1.00f))
                               : ImGui::GetStyleColorVec4(ImGuiCol_Text);
    ImGui::PushStyleColor(ImGuiCol_Button, idle_bg);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover_bg);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active_bg);
    ImGui::PushStyleColor(ImGuiCol_Text, txt_col);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(4);
    return clicked;
}

bool danger_button(const char* label, const ImVec2& size = ImVec2(0.0f, 0.0f)) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.84f, 0.19f, 0.20f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.74f, 0.14f, 0.15f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.64f, 0.10f, 0.12f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return clicked;
}

void draw_pill_badge(const char* label, const ImVec4& bg_col, const ImVec4& text_col) {
    ImGui::PushStyleColor(ImGuiCol_Button, bg_col);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bg_col);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, bg_col);
    ImGui::PushStyleColor(ImGuiCol_Text, text_col);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7.0f, 2.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::SmallButton(label);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(4);
}

bool primary_accent_button(const char* label, const ImVec2& size = ImVec2(0.0f, 0.0f)) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.39f, 0.92f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.12f, 0.33f, 0.85f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.28f, 0.76f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return clicked;
}

bool begin_setting_card(const char* id, float dpi_scale = 1.0f) {
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dpi_scale, 10.0f * dpi_scale));
    const bool open = ImGui::BeginChild(
        id, ImVec2(-1.0f, 0.0f), ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
    ImGui::PopStyleVar(2);
    return open;
}

} // namespace

std::string format_local_adb_endpoint(uint16_t adb_port) {
    if (adb_port == 0u) {
        return {};
    }
    return "127.0.0.1:" + std::to_string(static_cast<unsigned>(adb_port));
}

void sort_instance_cards(std::vector<HudInstanceCard>& cards, int sort_mode) noexcept {
    std::stable_sort(cards.begin(), cards.end(), [sort_mode](const HudInstanceCard& a, const HudInstanceCard& b) {
        if (sort_mode == 1) {
            if (case_insensitive_less(a.display_name, b.display_name)) {
                return true;
            }
            if (case_insensitive_less(b.display_name, a.display_name)) {
                return false;
            }
            return a.index < b.index;
        }
        if (sort_mode == 2) {
            if (a.running != b.running) {
                return a.running && !b.running;
            }
            return a.index < b.index;
        }
        return a.index < b.index;
    });
}

ImGuiOverlay::~ImGuiOverlay() {
    shutdown();
}

bool ImGuiOverlay::init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context) {
    if (initialized_) {
        return true;
    }
    if (hwnd == nullptr || device == nullptr || context == nullptr) {
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; // Avoid polluting working directory with imgui.ini.

    const UINT dpi = GetDpiForWindow(hwnd);
    dpi_scale_ = std::clamp((dpi >= 96u) ? (static_cast<float>(dpi) / 96.0f) : 1.0f, 1.0f, 2.5f);
    fonts_ = load_fluent_fonts(dpi_scale_);
    apply_fluent_theme(false, dpi_scale_);
    applied_dark_theme_ = false;
    device_ = device;

    if (!ImGui_ImplWin32_Init(hwnd)) {
        device_ = nullptr;
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX11_Init(device, context)) {
        device_ = nullptr;
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    initialized_ = true;
    return true;
}

void ImGuiOverlay::on_dpi_changed(uint32_t new_dpi) noexcept {
    if (!initialized_ || new_dpi < 96u) {
        return;
    }
    const float next_scale = std::clamp(static_cast<float>(new_dpi) / 96.0f, 1.0f, 2.5f);
    if (std::fabs(next_scale - dpi_scale_) < 0.01f) {
        return;
    }
    dpi_scale_ = next_scale;
    ImGui_ImplDX11_InvalidateDeviceObjects();
    ImGui::GetIO().Fonts->Clear();
    fonts_ = load_fluent_fonts(dpi_scale_);
    apply_fluent_theme(applied_dark_theme_, dpi_scale_);
    (void)ImGui_ImplDX11_CreateDeviceObjects();
}

std::optional<LRESULT> ImGuiOverlay::wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!initialized_) {
        return std::nullopt;
    }
    const LRESULT res = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam);
    if (res != 0) {
        return res;
    }
    return std::nullopt;
}

bool ImGuiOverlay::wants_mouse() const noexcept {
    return keymap_editor_.is_open() || (initialized_ && ImGui::GetIO().WantCaptureMouse);
}

bool ImGuiOverlay::wants_keyboard() const noexcept {
    return keymap_editor_.is_open() || (initialized_ && ImGui::GetIO().WantCaptureKeyboard);
}

uint32_t ImGuiOverlay::effective_top_bar_height(const HudState& state) const noexcept {
    if (state.fullscreen || state.manager_mode || state.settings_mode ||
        state.location_picker_mode || !state.toolbar_visible) {
        return 0u;
    }
    const uint32_t base = state.top_bar_height > 0u ? state.top_bar_height : kDefaultTopBarHeight;
    return scale_px(base, dpi_scale_);
}

uint32_t ImGuiOverlay::effective_right_dock_width(const HudState& state) const noexcept {
    if (state.fullscreen || state.manager_mode || state.settings_mode ||
        state.location_picker_mode || !state.toolbar_visible || state.right_dock_collapsed) {
        return 0u;
    }
    const uint32_t base = state.right_dock_width > 0u ? state.right_dock_width : kDefaultRightDockWidth;
    return scale_px(base, dpi_scale_);
}

void ImGuiOverlay::open_keymap_editor(
    const qiv::input::KeymapProfile& profile,
    std::string_view profile_name,
    std::vector<std::string> available_profiles) {
    keymap_editor_.open(profile, profile_name, std::move(available_profiles));
}

void ImGuiOverlay::set_keymap_editor_profile(
    const qiv::input::KeymapProfile& profile,
    std::string_view profile_name) {
    keymap_editor_.set_draft(profile, profile_name);
}

void ImGuiOverlay::set_keymap_available_profiles(std::vector<std::string> profiles) {
    keymap_editor_.set_available_profiles(std::move(profiles));
}

void ImGuiOverlay::close_keymap_editor() noexcept {
    keymap_editor_.close();
}

void ImGuiOverlay::render_top_control_bar(HudState& state) {
    if (state.fullscreen || !state.toolbar_visible) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const float bar_h = static_cast<float>(effective_top_bar_height(state));

    ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, bar_h), ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * sc, 5.0f * sc));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * sc, 4.0f * sc));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * sc, 4.0f * sc));

    constexpr ImGuiWindowFlags kTopBarFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    if (ImGui::Begin("##QivFluentTopBar", nullptr, kTopBarFlags)) {
        const bool ico = fonts_.has_segoe_icons;
        ImDrawList* dl = ImGui::GetWindowDrawList();

        // Left: Pinned Home / Instance tab (full-app tab bar) + active status dot.
        const std::string tab_label =
            state.active_instance_name.empty() ? "QivPlayer" : state.active_instance_name;
        const float avail_x = ImGui::GetWindowWidth();
        const TopBarLayout tbl = compute_top_bar_layout(avail_x, ico, state.gms.installing, sc);
        const float btn_h = 28.0f * sc;
        const float right_cluster_w =
            qiv::app::kExperimentalPlayFlowEnabled
                ? tbl.right_cluster_w
                : std::max(0.0f, tbl.right_cluster_w - tbl.gms_btn_w - 4.0f * sc);
        const bool any_app_active = std::any_of(
            state.app_tabs.begin(), state.app_tabs.end(),
            [](const HudAppTab& t) { return t.active; });

        const float home_max_w = state.app_tabs.empty()
                                     ? std::max(80.0f * sc, tbl.title_max_w - (tbl.show_status_chip ? 132.0f * sc : 0.0f))
                                     : std::clamp(avail_x * 0.20f, 84.0f * sc, 152.0f * sc);
        std::string fitted_title = tab_label;
        bool title_truncated = false;
        if (fonts_.semibold != nullptr) {
            ImGui::PushFont(fonts_.semibold);
        }
        const float text_budget = std::max(36.0f * sc, home_max_w - 28.0f * sc);
        if (ImGui::CalcTextSize(fitted_title.c_str()).x > text_budget && fitted_title.size() > 4u) {
            title_truncated = true;
            while (fitted_title.size() > 3u &&
                   ImGui::CalcTextSize((fitted_title + "...").c_str()).x > text_budget) {
                fitted_title.pop_back();
                while (!fitted_title.empty() &&
                       (static_cast<unsigned char>(fitted_title.back()) & 0xC0u) == 0x80u) {
                    fitted_title.pop_back();
                }
            }
            fitted_title += "...";
        }
        const float home_pill_w = std::min(
            home_max_w,
            std::max(72.0f * sc, ImGui::CalcTextSize(fitted_title.c_str()).x + 30.0f * sc));
        const ImVec2 home_p = ImGui::GetCursorScreenPos();
        const bool home_active = !any_app_active;
        const ImVec4 tab_bg_active = state.dark_theme
                                         ? ImVec4(0.18f, 0.22f, 0.29f, 1.0f)
                                         : ImVec4(1.00f, 1.00f, 1.00f, 1.0f);
        const ImVec4 tab_bg_idle = state.dark_theme
                                       ? ImVec4(0.12f, 0.14f, 0.19f, 0.65f)
                                       : ImVec4(0.92f, 0.94f, 0.97f, 0.85f);
        const ImVec4 tab_bg_hover = state.dark_theme
                                        ? ImVec4(0.21f, 0.25f, 0.33f, 1.0f)
                                        : ImVec4(0.96f, 0.97f, 0.99f, 1.0f);

        ImGui::PushStyleColor(ImGuiCol_Button, home_active ? tab_bg_active : tab_bg_idle);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, tab_bg_hover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, tab_bg_active);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * sc);
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
        const std::string home_btn_lbl = "    " + fitted_title + "##QivHomeTab";
        if (ImGui::Button(home_btn_lbl.c_str(), ImVec2(home_pill_w, btn_h))) {
            if (state.has_vm_session) {
                state.pending_nav_action = HudNavAction::Home;
            }
        }
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(3);

        const ImU32 status_col = state.boot.active
                                     ? IM_COL32(245, 158, 11, 255)
                                     : (state.gfx.active ? IM_COL32(22, 163, 74, 255)
                                                         : IM_COL32(59, 130, 246, 255));
        dl->AddCircleFilled(ImVec2(home_p.x + 11.0f * sc, home_p.y + btn_h * 0.5f), 4.0f * sc, status_col, 16);
        if (home_active) {
            const ImU32 acc_col = state.dark_theme ? IM_COL32(96, 205, 255, 255) : IM_COL32(0, 120, 212, 255);
            dl->AddRectFilled(
                ImVec2(home_p.x + 8.0f * sc, home_p.y + btn_h - 2.5f * sc),
                ImVec2(home_p.x + home_pill_w - 8.0f * sc, home_p.y + btn_h),
                acc_col, 1.5f * sc);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s (Android Home)", title_truncated ? tab_label.c_str() : tab_label.c_str());
        }
        if (fonts_.semibold != nullptr) {
            ImGui::PopFont();
        }

        const float win_x = ImGui::GetWindowPos().x;
        const float home_end_x = ImGui::GetItemRectMax().x - win_x;
        float left_content_end_x = home_end_x;

        // Full-App Tabs (one running Android app per tab) with responsive Portrait/Landscape overflow.
        if (!state.app_tabs.empty() && state.has_vm_session) {
            const float tabs_start_x = home_end_x + 4.0f * sc;
            const float tabs_right_limit = std::max(tabs_start_x, avail_x - right_cluster_w - 8.0f * sc);
            const float tabs_avail_w = std::max(0.0f, tabs_right_limit - tabs_start_x);
            const AppTabBarLayout tab_layout =
                compute_app_tab_bar_layout(tabs_avail_w, state.app_tabs.size(), sc);

            // Build display order prioritizing the currently active app tab into the visible slice.
            std::vector<size_t> order;
            order.reserve(state.app_tabs.size());
            size_t active_idx = state.app_tabs.size();
            for (size_t i = 0u; i < state.app_tabs.size(); ++i) {
                if (state.app_tabs[i].active) {
                    active_idx = i;
                }
                order.push_back(i);
            }
            if (active_idx < state.app_tabs.size() && tab_layout.visible_count > 0u &&
                active_idx >= tab_layout.visible_count) {
                order.erase(order.begin() + static_cast<std::ptrdiff_t>(active_idx));
                order.insert(order.begin(), active_idx);
            }

            const float close_btn_w = 20.0f * sc;
            for (size_t vis = 0u; vis < tab_layout.visible_count; ++vis) {
                const auto& tab = state.app_tabs[order[vis]];
                ImGui::SameLine(0.0f, 4.0f * sc);
                const ImVec2 tp = ImGui::GetCursorScreenPos();
                const float tw = tab_layout.tab_width;
                const float body_w = std::max(36.0f * sc, tw - close_btn_w);

                std::string label = tab.title.empty() ? tab.package_name : tab.title;
                const float lbl_budget = std::max(20.0f * sc, body_w - 14.0f * sc);
                if (ImGui::CalcTextSize(label.c_str()).x > lbl_budget && label.size() > 3u) {
                    while (label.size() > 2u && ImGui::CalcTextSize((label + "...").c_str()).x > lbl_budget) {
                        label.pop_back();
                    }
                    label += "...";
                }

                ImGui::PushID(tab.task_id);
                ImGui::PushStyleColor(ImGuiCol_Button, tab.active ? tab_bg_active : tab_bg_idle);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, tab_bg_hover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, tab_bg_active);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * sc);
                ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
                if (ImGui::Button((label + "##AppTabBody").c_str(), ImVec2(body_w, btn_h))) {
                    state.pending_ui_action.kind = HudUiActionKind::ActivateAppTab;
                    state.pending_ui_action.target_task_id = tab.task_id;
                    state.pending_ui_action.target_package_name = tab.package_name;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s\n(%s)", tab.title.c_str(), tab.package_name.c_str());
                }
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.86f, 0.22f, 0.22f, 0.90f));
                if (ImGui::Button("x##AppTabClose", ImVec2(close_btn_w, btn_h))) {
                    state.pending_ui_action.kind = HudUiActionKind::CloseAppTab;
                    state.pending_ui_action.target_task_id = tab.task_id;
                    state.pending_ui_action.target_package_name = tab.package_name;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Close %s", tab.title.c_str());
                }
                left_content_end_x = ImGui::GetItemRectMax().x - win_x;
                ImGui::PopStyleColor(4);
                ImGui::PopStyleVar(2);
                ImGui::PopID();

                if (tab.active) {
                    const ImU32 acc_col = state.dark_theme ? IM_COL32(96, 205, 255, 255) : IM_COL32(0, 120, 212, 255);
                    dl->AddRectFilled(
                        ImVec2(tp.x + 6.0f * sc, tp.y + btn_h - 2.5f * sc),
                        ImVec2(tp.x + tw - 6.0f * sc, tp.y + btn_h),
                        acc_col, 1.5f * sc);
                }
            }

            if (tab_layout.show_overflow_button) {
                ImGui::SameLine(0.0f, 4.0f * sc);
                char ov_lbl[24]{};
                std::snprintf(ov_lbl, sizeof(ov_lbl), "+%zu##AppTabsOv", tab_layout.overflow_count);
                if (ghost_icon_button(ov_lbl, false, state.dark_theme, ImVec2(44.0f * sc, btn_h))) {
                    ImGui::OpenPopup("##QivAppTabsOverflow");
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Show all %zu open apps", state.app_tabs.size());
                }
                left_content_end_x = ImGui::GetItemRectMax().x - win_x;
                if (ImGui::BeginPopup("##QivAppTabsOverflow")) {
                    ImGui::TextDisabled("Open Android Apps (%zu)", state.app_tabs.size());
                    ImGui::Separator();
                    for (const auto& tab : state.app_tabs) {
                        ImGui::PushID(tab.task_id);
                        if (ImGui::Selectable(tab.title.c_str(), tab.active, 0, ImVec2(160.0f * sc, 24.0f * sc))) {
                            state.pending_ui_action.kind = HudUiActionKind::ActivateAppTab;
                            state.pending_ui_action.target_task_id = tab.task_id;
                            state.pending_ui_action.target_package_name = tab.package_name;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine(0.0f, 6.0f * sc);
                        if (ImGui::SmallButton("x##OvClose")) {
                            state.pending_ui_action.kind = HudUiActionKind::CloseAppTab;
                            state.pending_ui_action.target_task_id = tab.task_id;
                            state.pending_ui_action.target_package_name = tab.package_name;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndPopup();
                }
            }
        } else if (state.gfx.active && tbl.show_status_chip) {
            ImGui::SameLine(0.0f, 8.0f * sc);
            char chip[48]{};
            std::snprintf(
                chip, sizeof(chip), "%s  |  %.0f FPS",
                state.active_net_mode == "ethernet" ? "ETH" : "Wi-Fi",
                state.fps);
            const ImVec4 chip_bg = state.dark_theme
                                       ? ImVec4(0.17f, 0.20f, 0.26f, 1.0f)
                                       : ImVec4(0.91f, 0.93f, 0.97f, 1.0f);
            const ImVec4 chip_fg = state.dark_theme
                                       ? ImVec4(0.75f, 0.81f, 0.90f, 1.0f)
                                       : ImVec4(0.28f, 0.34f, 0.44f, 1.0f);
            draw_pill_badge(chip, chip_bg, chip_fg);
            left_content_end_x = ImGui::GetItemRectMax().x - win_x;
        }

        // Right-aligned Fluent action cluster: [Play Store], [Rotate, Screenshot, APK, Keymap], Instances, Settings, More.
        const float icon_btn_w = tbl.icon_btn_w;
        ImGui::SameLine(std::max(left_content_end_x + 6.0f * sc, avail_x - right_cluster_w));

        const bool vm_controls_enabled = state.has_vm_session;
        bool right_item_placed = false;
        ImGui::BeginDisabled(!vm_controls_enabled);
        if constexpr (qiv::app::kExperimentalPlayFlowEnabled) {
            const float gms_btn_w = tbl.gms_btn_w;
            if (state.gms.installing) {
                char gms_prog[40]{};
                std::snprintf(gms_prog, sizeof(gms_prog), "Play %.0f%%", state.gms.progress * 100.0f);
                if (primary_accent_button(gms_prog, ImVec2(gms_btn_w, btn_h))) {
                    state.gms.target_instance_id = state.active_instance_id;
                    state.show_gms_modal = true;
                }
            } else if (state.gms.enabled_for_instance && state.gms.overlay_present) {
                ImGui::PushStyleColor(ImGuiCol_Button, state.dark_theme
                                                           ? ImVec4(0.09f, 0.28f, 0.18f, 0.85f)
                                                           : ImVec4(0.89f, 0.97f, 0.92f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, state.dark_theme
                                                                  ? ImVec4(0.11f, 0.35f, 0.22f, 0.95f)
                                                                  : ImVec4(0.82f, 0.94f, 0.87f, 1.00f));
                ImGui::PushStyleColor(ImGuiCol_Text, state.dark_theme
                                                         ? ImVec4(0.45f, 0.94f, 0.65f, 1.00f)
                                                         : ImVec4(0.08f, 0.48f, 0.25f, 1.00f));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
                std::string lbl = std::string(icon_or_fallback(ico, icons::kStore, "")) + (ico ? " Play OK" : "Play OK");
                if (ImGui::Button(lbl.c_str(), ImVec2(gms_btn_w, btn_h))) {
                    state.gms.target_instance_id = state.active_instance_id;
                    state.show_gms_modal = true;
                }
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(3);
            } else {
                std::string lbl = std::string(icon_or_fallback(ico, icons::kStore, "")) + (ico ? " Play Store" : "Play");
                if (primary_accent_button(lbl.c_str(), ImVec2(gms_btn_w, btn_h))) {
                    state.gms.target_instance_id = state.active_instance_id;
                    state.show_gms_modal = true;
                }
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Google Play Integration \xE2\x80\x94 Experimental");
            }
            right_item_placed = true;
        }

        if (!tbl.compact_actions) {
            if (right_item_placed) {
                ImGui::SameLine();
            }
            if (ghost_icon_button(
                    (std::string(icon_or_fallback(ico, icons::kRotate, "Rot")) + "##TopRotate").c_str(),
                    false, state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
                state.pending_ui_action.kind = HudUiActionKind::RotateDevice;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Rotate Landscape / Portrait (restarts display cleanly)"); }
            right_item_placed = true;

            ImGui::SameLine();
            if (ghost_icon_button(
                    (std::string(icon_or_fallback(ico, icons::kCamera, "Shot")) + "##TopShot").c_str(),
                    false, state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
                state.pending_ui_action.kind = HudUiActionKind::TakeScreenshot;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Capture Screenshot (F12)"); }

            ImGui::SameLine();
            if (ghost_icon_button(
                    (std::string(icon_or_fallback(ico, icons::kInstall, "APK")) + "##TopApk").c_str(),
                    false, state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
                state.pending_ui_action.kind = HudUiActionKind::InstallApk;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Install APK..."); }

            ImGui::SameLine();
            if (ghost_icon_button(
                    (std::string(icon_or_fallback(ico, icons::kKeyboard, "Keys")) + "##TopKeymap").c_str(),
                    keymap_editor_.is_open(), state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
                if (keymap_editor_.is_open()) {
                    state.pending_ui_action.kind = HudUiActionKind::ApplyKeymapLive;
                    state.pending_ui_action.keymap_profile = keymap_editor_.draft();
                    keymap_editor_.close();
                } else {
                    state.request_open_keymap_editor = true;
                }
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Visual Keymap Editor"); }
        }
        ImGui::EndDisabled();

        if (right_item_placed) {
            ImGui::SameLine();
        }
        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kDevices, "Devs")) + "##TopDevices").c_str(),
                false, state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
            state.pending_ui_action.kind = HudUiActionKind::OpenManagerWindow;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Open Multi-Device Manager Window"); }

        ImGui::SameLine();
        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kSettings, "Cfg")) + "##TopSettings").c_str(),
                false, state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
            state.pending_ui_action.kind = HudUiActionKind::OpenSettingsWindow;
            state.pending_ui_action.target_instance_id = state.active_instance_id;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Open Device Settings Window"); }

        ImGui::SameLine();
        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kMore, "...")) + "##TopMore").c_str(),
                false, state.dark_theme, ImVec2(icon_btn_w, btn_h))) {
            ImGui::OpenPopup("##QivToolsDropdown");
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("More tools & options"); }

        if (ImGui::BeginPopup("##QivToolsDropdown")) {
            if (tbl.compact_actions) {
                ImGui::BeginDisabled(!state.has_vm_session);
                if (ImGui::MenuItem("Rotate Landscape / Portrait")) {
                    state.pending_ui_action.kind = HudUiActionKind::RotateDevice;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                }
                if (ImGui::MenuItem("Capture Screenshot", "F12")) {
                    state.pending_ui_action.kind = HudUiActionKind::TakeScreenshot;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                }
                if (ImGui::MenuItem("Install APK...")) {
                    state.pending_ui_action.kind = HudUiActionKind::InstallApk;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                }
                if (ImGui::MenuItem("Visual Keymap Editor", nullptr, keymap_editor_.is_open())) {
                    if (keymap_editor_.is_open()) {
                        state.pending_ui_action.kind = HudUiActionKind::ApplyKeymapLive;
                        state.pending_ui_action.keymap_profile = keymap_editor_.draft();
                        keymap_editor_.close();
                    } else {
                        state.request_open_keymap_editor = true;
                    }
                }
                ImGui::EndDisabled();
                ImGui::Separator();
            }
            bool fs = state.fullscreen;
            if (ImGui::MenuItem("Borderless Fullscreen", "F11", &fs)) {
                state.pending_ui_action.kind = HudUiActionKind::ToggleFullscreen;
            }
            bool pinned = state.always_on_top;
            if (ImGui::MenuItem("Always on Top", nullptr, &pinned)) {
                state.pending_ui_action.kind = HudUiActionKind::ToggleAlwaysOnTop;
            }
            ImGui::BeginDisabled(!state.has_vm_session);
            bool muted = state.audio_muted;
            if (ImGui::MenuItem("Mute Audio", nullptr, &muted)) {
                state.pending_ui_action.kind = HudUiActionKind::ToggleMute;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::BeginMenu("Camera Source")) {
                const std::string& cur_cam = state.active_camera_source;
                if (ImGui::MenuItem("Auto Webcam (Default)", nullptr, cur_cam == "auto_webcam" || cur_cam.empty())) {
                    state.pending_ui_action.kind = HudUiActionKind::SetCameraSource;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                    state.pending_ui_action.target_camera_source = "auto_webcam";
                }
                bool matched_webcam = false;
                for (const auto& cam : state.host_webcams) {
                    const std::string tok = "webcam:" + cam.id;
                    const std::string lbl = cam.name + "##qcam_" + cam.id;
                    const bool is_cur = (cur_cam == tok);
                    if (is_cur) {
                        matched_webcam = true;
                    }
                    if (ImGui::MenuItem(lbl.c_str(), nullptr, is_cur)) {
                        state.pending_ui_action.kind = HudUiActionKind::SetCameraSource;
                        state.pending_ui_action.target_instance_id = state.active_instance_id;
                        state.pending_ui_action.target_camera_source = tok;
                    }
                }
                if (!matched_webcam && cur_cam.starts_with("webcam:")) {
                    const std::string lbl =
                        "Unplugged Webcam (" + cur_cam.substr(7u) + ")##qcam_unplugged";
                    (void)ImGui::MenuItem(lbl.c_str(), nullptr, true, false);
                }
                if (ImGui::MenuItem("Screen Region (Virtual Camera)", nullptr, cur_cam == "screen_region")) {
                    state.pending_ui_action.kind = HudUiActionKind::SetCameraSource;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                    state.pending_ui_action.target_camera_source = "screen_region";
                }
                if (ImGui::MenuItem("Image / QR Code File...", nullptr, cur_cam == "image_file")) {
                    state.pending_ui_action.kind = HudUiActionKind::BrowseCameraImageFile;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                }
                if (ImGui::MenuItem("Video File (MP4)...", nullptr, cur_cam == "video_file")) {
                    state.pending_ui_action.kind = HudUiActionKind::BrowseCameraVideoFile;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                }
                if (ImGui::MenuItem("AOSP Virtual Scene", nullptr, cur_cam == "virtual")) {
                    state.pending_ui_action.kind = HudUiActionKind::SetCameraSource;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                    state.pending_ui_action.target_camera_source = "virtual";
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Refresh Webcams")) {
                    state.pending_ui_action.kind = HudUiActionKind::RefreshCameras;
                    state.pending_ui_action.target_instance_id = state.active_instance_id;
                }
                ImGui::EndMenu();
            }
            if (ImGui::MenuItem("Virtual Location...")) {
                state.pending_ui_action.kind = HudUiActionKind::OpenLocationPicker;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::MenuItem("Disk Cleanup (fstrim)")) {
                state.pending_ui_action.kind = HudUiActionKind::DiskCleanup;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            ImGui::EndDisabled();
            bool dock_shown = !state.right_dock_collapsed;
            if (ImGui::MenuItem("Right Quick-Tool Dock", nullptr, &dock_shown)) {
                state.right_dock_collapsed = !dock_shown;
            }
            bool dark = state.dark_theme;
            if (ImGui::MenuItem("Dark Theme", nullptr, &dark)) {
                state.dark_theme = dark;
                state.pending_ui_action.kind = HudUiActionKind::ToggleTheme;
            }
            bool hud_vis = state.visible;
            if (ImGui::MenuItem("Telemetry HUD", "F2", &hud_vis)) {
                state.visible = hud_vis;
            }
            ImGui::Separator();
            ImGui::BeginDisabled(!state.has_vm_session);
            if (ImGui::MenuItem("Wake / Power")) {
                state.pending_nav_action = HudNavAction::Power;
            }
            if (ImGui::MenuItem("Restart Device")) {
                state.pending_ui_action.kind = HudUiActionKind::RestartDevice;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            ImGui::EndDisabled();
            ImGui::EndPopup();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
}

void ImGuiOverlay::render_right_quick_dock(HudState& state) {
    if (state.fullscreen || state.manager_mode || state.settings_mode ||
        state.location_picker_mode || !state.toolbar_visible) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const float bar_h = static_cast<float>(effective_top_bar_height(state));
    const float avail_h = std::max(1.0f, vp->WorkSize.y - bar_h);
    const bool ico = fonts_.has_segoe_icons;

    constexpr ImGuiWindowFlags kDockFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    if (state.right_dock_collapsed) {
        // Compact expand tab tucked at the top-right edge (does not reserve viewport width).
        const float tab_w = 24.0f * sc;
        const float tab_h = 44.0f * sc;
        ImGui::SetNextWindowPos(
            ImVec2(vp->WorkPos.x + vp->WorkSize.x - tab_w, vp->WorkPos.y + bar_h + 14.0f * sc),
            ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(tab_w, tab_h), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * sc);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(1.0f, 4.0f * sc));
        ImGui::SetNextWindowBgAlpha(0.86f);
        if (ImGui::Begin("##QivRightDockTab", nullptr, kDockFlags)) {
            if (ghost_icon_button(
                    (std::string(icon_or_fallback(ico, icons::kChevronLeft, "<")) + "##ExpandDock").c_str(),
                    false, state.dark_theme, ImVec2(tab_w - 2.0f, tab_h - 8.0f * sc))) {
                state.right_dock_collapsed = false;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Expand Quick-Tool Dock"); }
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }

    const float dock_w = static_cast<float>(effective_right_dock_width(state));
    ImGui::SetNextWindowPos(
        ImVec2(vp->WorkPos.x + vp->WorkSize.x - dock_w, vp->WorkPos.y + bar_h),
        ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(dock_w, avail_h), ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    const float dock_btn_h = compute_right_dock_button_height(avail_h, sc);
    const float dock_gap = (dock_btn_h < 30.0f * sc) ? (3.0f * sc) : (6.0f * sc);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(5.0f * sc, 6.0f * sc));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * sc, dock_gap));

    if (ImGui::Begin("##QivRightQuickDock", nullptr, kDockFlags)) {
        const ImVec2 btn_sz(dock_w - 10.0f * sc, dock_btn_h);

        ImGui::BeginDisabled(!state.has_vm_session);
        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kBack, "<")) + "##DockBack").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.pending_nav_action = HudNavAction::Back;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Android Back (Esc / Right-Click)"); }

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kHome, "H")) + "##DockHome").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.pending_nav_action = HudNavAction::Home;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Android Home"); }

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kApps, "[]")) + "##DockApps").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.pending_nav_action = HudNavAction::Recents;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Recent Apps / Overview"); }

        ImGui::Separator();

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kAim, "Aim")) + "##DockAim").c_str(),
                state.input.aim_locked, state.dark_theme, btn_sz)) {
            state.pending_nav_action = HudNavAction::ToggleAimLock;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(state.input.aim_locked ? "Aim Lock ON (F1 to unlock)" : "Toggle FPS Aim Lock (F1)");
        }

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kVolUp, "V+")) + "##DockVolUp").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.pending_nav_action = HudNavAction::VolumeUp;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Volume Up"); }

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kVolDown, "V-")) + "##DockVolDn").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.pending_nav_action = HudNavAction::VolumeDown;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Volume Down"); }

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kMute, "Mut")) + "##DockMute").c_str(),
                state.audio_muted, state.dark_theme, btn_sz)) {
            state.pending_ui_action.kind = HudUiActionKind::ToggleMute;
            state.pending_ui_action.target_instance_id = state.active_instance_id;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(state.audio_muted ? "Unmute Audio" : "Mute Audio");
        }

        ImGui::Separator();

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kCamera, "Pic")) + "##DockShot").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.pending_ui_action.kind = HudUiActionKind::TakeScreenshot;
            state.pending_ui_action.target_instance_id = state.active_instance_id;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Screenshot (F12)"); }

        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kKeyboard, "Key")) + "##DockKeys").c_str(),
                keymap_editor_.is_open(), state.dark_theme, btn_sz)) {
            if (keymap_editor_.is_open()) {
                state.pending_ui_action.kind = HudUiActionKind::ApplyKeymapLive;
                state.pending_ui_action.keymap_profile = keymap_editor_.draft();
                keymap_editor_.close();
            } else {
                state.request_open_keymap_editor = true;
            }
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Visual Keymap Editor"); }
        ImGui::EndDisabled();

        const float bottom_y = avail_h - dock_btn_h - 8.0f * sc;
        if (bottom_y > ImGui::GetCursorPosY() + 4.0f * sc) {
            ImGui::SetCursorPosY(bottom_y);
        }
        if (ghost_icon_button(
                (std::string(icon_or_fallback(ico, icons::kChevronRight, ">")) + "##CollapseDock").c_str(),
                false, state.dark_theme, btn_sz)) {
            state.right_dock_collapsed = true;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Collapse Quick-Tool Dock"); }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

void ImGuiOverlay::render_telemetry_hud(HudState& state) {
    if (!state.visible) {
        return;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const float top_y = static_cast<float>(effective_top_bar_height(state)) + 12.0f * sc;
    const auto [hud_w, hud_h] = compute_modal_bounds(vp->WorkSize.x, vp->WorkSize.y, 440.0f, 380.0f, sc);
    ImGui::SetNextWindowPos(ImVec2(14.0f * sc, top_y), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(hud_w, hud_h), ImGuiCond_FirstUseEver);

    if (ImGui::Begin("QivPlayer - Host Telemetry", &state.visible)) {
        ImGui::Text("Presentation: DXGI 1.3 Flip-Discard (MaxLatency=1)");
        ImGui::Text("FPS: %.1f   |   p50: %.2f ms   |   p99: %.2f ms",
                    state.fps, state.p50_ms, state.p99_ms);
        ImGui::Checkbox("VSync", &state.vsync);
        ImGui::SameLine();
        ImGui::TextDisabled(state.tearing_supported ? "(Tearing supported)" : "(Tearing unavailable)");

        if (state.gfx.active) {
            ImGui::SeparatorText("Guest Paravirt Graphics (Zero-Copy)");
            ImGui::TextColored(ImVec4(0.14f, 0.65f, 0.34f, 1.0f),
                               "Backend: %s",
                               state.gfx.renderer_name.empty() ? "ANGLE D3D11" : state.gfx.renderer_name.c_str());
            ImGui::Text("Guest Frames: %llu   |   Surface: %ux%u",
                        static_cast<unsigned long long>(state.gfx.guest_frames),
                        state.gfx.frame_width,
                        state.gfx.frame_height);
            ImGui::Text("Active ASG Contexts: %u   |   CPU Readbacks: %llu",
                        state.gfx.active_contexts,
                        static_cast<unsigned long long>(state.gfx.cpu_readbacks));
            ImGui::Text("Transcoded Textures: %llu   |   VRAM Saved: %.2f MiB",
                        static_cast<unsigned long long>(state.gfx.transcoded_textures),
                        bytes_to_mib(state.gfx.transcoded_vram_saved_bytes));
            const std::string shader_line = format_hud_shader_cache_line(state.gfx);
            ImGui::TextUnformatted(shader_line.c_str());
            const std::string vk_line = format_hud_vulkan_telemetry_line(state.gfx);
            if (!vk_line.empty()) {
                ImGui::TextUnformatted(vk_line.c_str());
            }
        }

        ImGui::SeparatorText("Memory Footprint");
        ImGui::Text("Pre-D3D11 Shell Private WS: %.2f MiB (budget < 20 MiB)",
                    bytes_to_mib(state.pre_d3d11_mem.private_working_set_bytes));
        ImGui::Text("Live Private Working Set:   %.2f MiB",
                    bytes_to_mib(state.current_mem.private_working_set_bytes));
        ImGui::Text("Live Total Working Set:     %.2f MiB",
                    bytes_to_mib(state.current_mem.total_working_set_bytes));
        ImGui::Text("Process Commit Charge:      %.2f MiB",
                    bytes_to_mib(state.current_mem.commit_charge_bytes));

        if (state.memory.balloon_active) {
            ImGui::SeparatorText("Guest Memory & Balloon (64 MiB Slabs)");
            ImGui::Text("Slabs: %u active / %u ballooned (%u total)",
                        state.memory.committed_slabs,
                        state.memory.ballooned_slabs,
                        state.memory.total_slabs);
            ImGui::Text("Guest RAM: %.1f MiB avail / %.1f MiB total",
                        static_cast<double>(state.memory.guest_mem_available_kb) / 1024.0,
                        static_cast<double>(state.memory.guest_mem_total_kb) / 1024.0);
            ImGui::Text("ZRAM LZ4 Used: %.1f MiB   |   Slab Pinning: %s",
                        static_cast<double>(state.memory.guest_zram_used_kb) / 1024.0,
                        state.memory.slabs_pinned ? "Pinned (Active)" : "Unpinned");
            if (ImGui::Button("Reclaim Idle Slabs")) {
                state.memory.request_reclaim_slabs = true;
            }
            ImGui::SameLine();
            ImGui::Checkbox("Auto Reclaim", &state.memory.auto_reclaim);
        }

        ImGui::SeparatorText("Host Hardware Profile");
        const std::string gpu_name = wide_to_utf8(state.adapter.description);
        ImGui::Text("GPU: %s (%.0f MiB VRAM)",
                    gpu_name.empty() ? "Unknown" : gpu_name.c_str(),
                    bytes_to_mib(state.adapter.dedicated_vram_bytes));
        ImGui::Text("Tier: %s  |  Host RAM: %.1f GiB  |  CPUs: %u",
                    hardware_tier_name(state.hardware.tier),
                    static_cast<double>(state.hardware.host_ram_bytes) / (1024.0 * 1024.0 * 1024.0),
                    state.hardware.logical_cpus);
        ImGui::Text("Guest Preset: %u vCPUs, %u-%u MiB RAM, low_ram=%s, pin=%s",
                    state.hardware.recommended_vcpus,
                    state.hardware.initial_ram_mb,
                    state.hardware.max_ram_mb,
                    state.hardware.low_ram_guest ? "true" : "false",
                    state.hardware.pin_slabs ? "true" : "false");

        if (state.input.active) {
            ImGui::SeparatorText("Guest Input (Raw Input -> qiv_touch)");
            if (state.input.aim_locked) {
                ImGui::TextColored(ImVec4(0.85f, 0.55f, 0.10f, 1.0f),
                                   "Mode: AIM LOCKED (F1 to unlock | F2 hide HUD)");
            } else {
                ImGui::Text("Mode: UI Cursor (F1 Aim Lock | F2 HUD | F11 Fullscreen | F12 Screenshot)");
            }
            ImGui::Text("Active Touches: %u   |   Events: %llu (dropped: %llu)",
                        state.input.active_touches,
                        static_cast<unsigned long long>(state.input.events_pushed),
                        static_cast<unsigned long long>(state.input.events_dropped));
        }

        ImGui::SeparatorText("DXGI <-> Vulkan Zero-Copy Interop");
        if (!state.interop.probed) {
            ImGui::TextDisabled("Status: Not probed (Vulkan ICD not loaded)");
            if (ImGui::Button("Run DXGI-Vulkan Interop Probe")) {
                state.request_probe_interop = true;
            }
        } else if (state.interop.ok) {
            ImGui::TextColored(ImVec4(0.14f, 0.65f, 0.34f, 1.0f),
                               "Status: VERIFIED (%s)", state.interop.device_name.c_str());
            ImGui::TextWrapped("%s", state.interop.diagnostic.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.85f, 0.50f, 0.15f, 1.0f),
                               "Status: Fallback to ANGLE D3D11");
            ImGui::TextWrapped("%s", state.interop.diagnostic.c_str());
        }
    }
    ImGui::End();
}

void ImGuiOverlay::render_device_manager_content(HudState& state, bool standalone_window) {
    const bool ico = fonts_.has_segoe_icons;
    const float sc = dpi_scale_;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const bool compact_toolbar = (avail_w < 680.0f * sc);
    const float btn_h = 32.0f * sc;

    // Top action row: [+ New] [Batch] [Refresh] [Batch Launch/Stop] ... [Search] [Sort] [Theme]
    std::string new_lbl = std::string(icon_or_fallback(ico, icons::kAdd, "+")) + " New";
    if (primary_accent_button(new_lbl.c_str(), ImVec2(92.0f * sc, btn_h))) {
        const size_t next_idx = state.instances.size();
        std::snprintf(new_instance_name_, sizeof(new_instance_name_),
                      "QivPlayer %zu", next_idx + 1u);
        ImGui::OpenPopup("##QivCreateInstancePopup");
    }
    ImGui::SameLine();
    if (ImGui::Button(batch_mode_ ? "Batch: Done" : "Batch", ImVec2(92.0f * sc, btn_h))) {
        batch_mode_ = !batch_mode_;
        if (!batch_mode_) {
            batch_selected_ids_.clear();
        }
    }
    ImGui::SameLine();
    std::string ref_lbl = std::string(icon_or_fallback(ico, icons::kRefresh, "Ref")) + "##MgrRef";
    if (ImGui::Button(ref_lbl.c_str(), ImVec2((ico ? 36.0f : 72.0f) * sc, btn_h))) {
        state.pending_ui_action.kind = HudUiActionKind::RefreshInstances;
    }
    if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Refresh Instances & Thumbnails"); }

    if (batch_mode_ && !batch_selected_ids_.empty()) {
        std::vector<std::string> launch_ids;
        std::vector<std::string> stop_ids;
        for (const auto& id : batch_selected_ids_) {
            for (const auto& c : state.instances) {
                if (c.id == id) {
                    if (c.running) {
                        stop_ids.push_back(id);
                    } else {
                        launch_ids.push_back(id);
                    }
                    break;
                }
            }
        }
        if (!launch_ids.empty()) {
            ImGui::SameLine();
            char launch_lbl[48]{};
            std::snprintf(launch_lbl, sizeof(launch_lbl), "Launch (%zu)", launch_ids.size());
            if (primary_accent_button(launch_lbl, ImVec2(106.0f * sc, btn_h))) {
                state.pending_ui_action.kind = HudUiActionKind::LaunchInstance;
                state.pending_ui_action.target_instance_id = launch_ids.front();
                state.pending_ui_action.batch_instance_ids = std::move(launch_ids);
                batch_selected_ids_.clear();
            }
        }
        if (!stop_ids.empty()) {
            ImGui::SameLine();
            char stop_lbl[48]{};
            std::snprintf(stop_lbl, sizeof(stop_lbl), "Stop (%zu)", stop_ids.size());
            if (danger_button(stop_lbl, ImVec2(92.0f * sc, btn_h))) {
                state.pending_ui_action.kind = HudUiActionKind::StopInstance;
                state.pending_ui_action.target_instance_id = stop_ids.front();
                state.pending_ui_action.batch_instance_ids = std::move(stop_ids);
                batch_selected_ids_.clear();
            }
        }
    }

    if (!compact_toolbar) {
        ImGui::SameLine();
    }
    ImGui::SetNextItemWidth(compact_toolbar ? std::max(120.0f * sc, avail_w - 230.0f * sc) : 168.0f * sc);
    ImGui::InputTextWithHint("##InstSearch", "Search devices...", search_buf_, sizeof(search_buf_));

    ImGui::SameLine();
    ImGui::SetNextItemWidth(102.0f * sc);
    static constexpr const char* kSortModes[] = {"Sort: Index", "Sort: Name", "Sort: Running"};
    ImGui::Combo("##InstSort", &sort_mode_, kSortModes, 3);

    ImGui::SameLine();
    if (ImGui::Button(state.dark_theme ? "Light" : "Dark", ImVec2(58.0f * sc, btn_h))) {
        state.dark_theme = !state.dark_theme;
        state.pending_ui_action.kind = HudUiActionKind::ToggleTheme;
    }
    (void)standalone_window;

    if (ImGui::BeginPopupModal("##QivCreateInstancePopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Create New Android 16 Instance");
        ImGui::Spacing();
        ImGui::SetNextItemWidth(280.0f * sc);
        ImGui::InputText("Device Name", new_instance_name_, sizeof(new_instance_name_));
        ImGui::Spacing();
        if (primary_accent_button("Create", ImVec2(110.0f * sc, 30.0f * sc))) {
            state.pending_ui_action.kind = HudUiActionKind::CreateInstance;
            state.pending_ui_action.new_name = new_instance_name_;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f * sc, 30.0f * sc))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Scrollable instance cards list (sorted deterministically by sort_mode_).
    std::vector<HudInstanceCard> sorted_cards = state.instances;
    sort_instance_cards(sorted_cards, sort_mode_);

    const float list_h = standalone_window ? -1.0f : std::max(200.0f * sc, ImGui::GetContentRegionAvail().y);
    ImGui::BeginChild("##QivInstanceCardsList", ImVec2(0.0f, list_h), ImGuiChildFlags_None);

    const std::string_view filter(search_buf_);
    for (const auto& card : sorted_cards) {
        if (!contains_case_insensitive(card.display_name, filter) &&
            !contains_case_insensitive(card.id, filter)) {
            continue;
        }

        ImGui::PushID(card.id.c_str());
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * sc);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * sc, 12.0f * sc));

        const float list_w = ImGui::GetContentRegionAvail().x;
        const bool narrow_card = (list_w < 580.0f * sc);
        const float card_h = narrow_card ? (142.0f * sc) : (108.0f * sc);
        if (ImGui::BeginChild("##Card", ImVec2(-1.0f, card_h), ImGuiChildFlags_Border)) {
            if (batch_mode_) {
                auto it = std::find(batch_selected_ids_.begin(), batch_selected_ids_.end(), card.id);
                bool checked = (it != batch_selected_ids_.end());
                ImGui::SetCursorPosY(32.0f * sc);
                if (ImGui::Checkbox("##sel", &checked)) {
                    if (checked && it == batch_selected_ids_.end()) {
                        batch_selected_ids_.push_back(card.id);
                    } else if (!checked && it != batch_selected_ids_.end()) {
                        batch_selected_ids_.erase(it);
                    }
                }
                ImGui::SameLine();
                ImGui::SetCursorPosY(12.0f * sc);
            }

            // Left 16:9 thumbnail preview (scaled by dpi_scale_) — hides cleanly on very narrow portrait cards.
            if (list_w >= 460.0f * sc) {
                const ImVec2 thumb_sz = narrow_card ? ImVec2(112.0f * sc, 63.0f * sc) : ImVec2(144.0f * sc, 81.0f * sc);
                const ImVec2 thumb_min = ImGui::GetCursorScreenPos();
                const ImVec2 thumb_max(thumb_min.x + thumb_sz.x, thumb_min.y + thumb_sz.y);
                ImDrawList* dl = ImGui::GetWindowDrawList();

                const auto thumb_entry =
                    (device_ != nullptr && !card.thumbnail_path.empty())
                        ? thumbnail_cache_.get_or_load(device_, card.id, card.thumbnail_path)
                        : std::nullopt;
                if (thumb_entry.has_value() && thumb_entry->srv != nullptr) {
                    dl->AddImageRounded(
                        reinterpret_cast<ImTextureID>(thumb_entry->srv),
                        thumb_min,
                        thumb_max,
                        ImVec2(0.0f, 0.0f),
                        ImVec2(1.0f, 1.0f),
                        IM_COL32(255, 255, 255, 255),
                        8.0f * sc);
                    dl->AddRectFilledMultiColor(
                        ImVec2(thumb_min.x, thumb_max.y - 26.0f * sc),
                        thumb_max,
                        IM_COL32(0, 0, 0, 0),
                        IM_COL32(0, 0, 0, 0),
                        IM_COL32(0, 0, 0, 185),
                        IM_COL32(0, 0, 0, 185));
                } else {
                    const ImU32 grad_tl = card.running ? IM_COL32(24, 68, 152, 255) : IM_COL32(36, 46, 66, 255);
                    const ImU32 grad_br = card.running ? IM_COL32(15, 38, 88, 255) : IM_COL32(22, 28, 40, 255);
                    dl->AddRectFilledMultiColor(thumb_min, thumb_max, grad_tl, grad_tl, grad_br, grad_br);
                    const char* emblem = "Android 16";
                    const ImVec2 esz = ImGui::CalcTextSize(emblem);
                    dl->AddText(
                        ImVec2(thumb_min.x + (thumb_sz.x - esz.x) * 0.5f,
                               thumb_min.y + (thumb_sz.y - esz.y) * 0.5f - 2.0f * sc),
                        IM_COL32(220, 232, 248, 180),
                        emblem);
                }
                dl->AddRect(thumb_min, thumb_max, IM_COL32(255, 255, 255, 42), 8.0f * sc, 0, 1.0f);

                char idx_tag[20]{};
                std::snprintf(idx_tag, sizeof(idx_tag), "#%u", card.index);
                const ImVec2 isz = ImGui::CalcTextSize(idx_tag);
                dl->AddRectFilled(
                    ImVec2(thumb_min.x + 6.0f * sc, thumb_min.y + 6.0f * sc),
                    ImVec2(thumb_min.x + 16.0f * sc + isz.x, thumb_min.y + 10.0f * sc + isz.y),
                    IM_COL32(12, 16, 24, 185),
                    4.0f * sc);
                dl->AddText(ImVec2(thumb_min.x + 11.0f * sc, thumb_min.y + 8.0f * sc), IM_COL32(255, 255, 255, 240), idx_tag);

                const char* status_str = card.active_in_window
                                             ? "Running (Here)"
                                             : (card.running ? "Running" : "Powered Off");
                const ImU32 status_dot = card.running ? IM_COL32(34, 197, 94, 255) : IM_COL32(148, 163, 184, 220);
                dl->AddCircleFilled(ImVec2(thumb_min.x + 11.0f * sc, thumb_max.y - 11.0f * sc), 3.5f * sc, status_dot, 12);
                dl->AddText(
                    ImVec2(thumb_min.x + 19.0f * sc, thumb_max.y - 18.0f * sc),
                    IM_COL32(248, 250, 252, 245),
                    status_str);

                ImGui::Dummy(thumb_sz);
                ImGui::SameLine(0.0f, 14.0f * sc);
            }

            // Center metadata column.
            ImGui::BeginGroup();
            if (fonts_.semibold != nullptr) {
                ImGui::PushFont(fonts_.semibold);
            }
            ImGui::TextUnformatted(card.display_name.c_str());
            if (fonts_.semibold != nullptr) {
                ImGui::PopFont();
            }

            const ImVec4 a16_bg = ImVec4(0.09f, 0.24f, 0.36f, 1.0f);
            const ImVec4 a16_fg = ImVec4(0.95f, 0.98f, 1.00f, 1.0f);
            const ImVec4 neutral_bg = state.dark_theme
                                          ? ImVec4(0.22f, 0.24f, 0.29f, 1.0f)
                                          : ImVec4(0.93f, 0.94f, 0.96f, 1.0f);
            const ImVec4 neutral_fg = state.dark_theme
                                          ? ImVec4(0.88f, 0.90f, 0.94f, 1.0f)
                                          : ImVec4(0.24f, 0.28f, 0.34f, 1.0f);

            draw_pill_badge("Android 16", a16_bg, a16_fg);
            ImGui::SameLine(0.0f, 5.0f * sc);
            char cores_buf[24]{};
            std::snprintf(cores_buf, sizeof(cores_buf), "%u Cores", card.vcpus);
            draw_pill_badge(cores_buf, neutral_bg, neutral_fg);
            ImGui::SameLine(0.0f, 5.0f * sc);
            char ram_buf[36]{};
            std::snprintf(ram_buf, sizeof(ram_buf), "%.0f GB / %u GB",
                          static_cast<double>(card.ram_mb) / 1024.0,
                          card.storage_gb);
            draw_pill_badge(ram_buf, neutral_bg, neutral_fg);
            if (!narrow_card) {
                ImGui::SameLine(0.0f, 5.0f * sc);
                draw_pill_badge(card.net_mode == "ethernet" ? "Ethernet" : "Wi-Fi",
                                neutral_bg, neutral_fg);
            }
            if (card.gms_enabled) {
                ImGui::SameLine(0.0f, 5.0f * sc);
                draw_pill_badge("Play Store",
                                ImVec4(0.11f, 0.48f, 0.28f, 1.0f),
                                ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            }

            ImGui::TextDisabled("%ux%u @ %uHz | %u DPI | ADB :%u",
                                card.width, card.height, card.refresh_hz, card.dpi, card.adb_port);
            ImGui::EndGroup();

            // Right actions: [Launch / Stop] [...] — stacked cleanly at bottom on narrow cards so zero clipping.
            const float card_w = ImGui::GetWindowWidth();
            const float action_w = 134.0f * sc;
            if (narrow_card) {
                ImGui::SetCursorPos(ImVec2(std::max(14.0f * sc, card_w - action_w - 14.0f * sc), card_h - 44.0f * sc));
            } else {
                ImGui::SetCursorPos(ImVec2(std::max(14.0f * sc, card_w - action_w - 16.0f * sc), 34.0f * sc));
            }
            if (card.running) {
                std::string stop_btn = std::string(icon_or_fallback(ico, icons::kStop, "")) + (ico ? " Stop" : "Stop");
                if (danger_button(stop_btn.c_str(), ImVec2(86.0f * sc, 34.0f * sc))) {
                    state.pending_ui_action.kind = HudUiActionKind::StopInstance;
                    state.pending_ui_action.target_instance_id = card.id;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Gracefully shut down this instance"); }
            } else {
                std::string play_btn = std::string(icon_or_fallback(ico, icons::kPlay, "")) + (ico ? " Start" : "Launch");
                if (primary_accent_button(play_btn.c_str(), ImVec2(86.0f * sc, 34.0f * sc))) {
                    state.pending_ui_action.kind = HudUiActionKind::LaunchInstance;
                    state.pending_ui_action.target_instance_id = card.id;
                }
            }
            ImGui::SameLine();
            std::string more_btn = std::string(icon_or_fallback(ico, icons::kMore, "...")) + "##CardMore";
            if (ImGui::Button(more_btn.c_str(), ImVec2(34.0f * sc, 34.0f * sc))) {
                ImGui::OpenPopup("##InstCardMenu");
            }
            if (ImGui::BeginPopup("##InstCardMenu")) {
                if (ImGui::MenuItem("Device Settings")) {
                    state.pending_ui_action.kind = HudUiActionKind::OpenSettingsWindow;
                    state.pending_ui_action.target_instance_id = card.id;
                }
                if (ImGui::MenuItem("Disk Cleanup (fstrim)")) {
                    state.pending_ui_action.kind = HudUiActionKind::DiskCleanup;
                    state.pending_ui_action.target_instance_id = card.id;
                }
                if (ImGui::MenuItem("Rename")) {
                    rename_target_id_ = card.id;
                    copy_str_to_buf(rename_buf_, sizeof(rename_buf_), card.display_name);
                    open_rename_popup_ = true;
                }
                if (ImGui::MenuItem("Copy / Clone")) {
                    state.pending_ui_action.kind = HudUiActionKind::CloneInstance;
                    state.pending_ui_action.target_instance_id = card.id;
                    state.pending_ui_action.new_name = card.display_name + " Copy";
                }
                ImGui::Separator();
                const bool can_delete = can_delete_instance_card(card, state.instances.size());
                ImGui::BeginDisabled(!can_delete);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0.18f, 0.18f, 1.0f));
                if (ImGui::MenuItem("Delete")) {
                    delete_target_id_ = card.id;
                    delete_target_name_ = card.display_name;
                    open_delete_popup_ = true;
                }
                ImGui::PopStyleColor();
                ImGui::EndDisabled();
                if (!can_delete && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip(
                        card.running
                            ? "Power off this instance before deleting"
                            : "At least one instance must remain");
                }
                ImGui::EndPopup();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopID();
        ImGui::Spacing();
    }

    if (state.instances.empty()) {
        ImGui::TextDisabled("No Android instances found. Click '+ New' to create one.");
    }

    ImGui::EndChild();

    // Rename & Delete confirmation modals.
    if (open_rename_popup_) {
        ImGui::OpenPopup("##QivRenamePopup");
        open_rename_popup_ = false;
    }
    if (ImGui::BeginPopupModal("##QivRenamePopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Rename Android Instance");
        ImGui::SetNextItemWidth(260.0f);
        ImGui::InputText("Name", rename_buf_, sizeof(rename_buf_));
        ImGui::Spacing();
        if (primary_accent_button("Save", ImVec2(100.0f, 30.0f))) {
            state.pending_ui_action.kind = HudUiActionKind::RenameInstance;
            state.pending_ui_action.target_instance_id = rename_target_id_;
            state.pending_ui_action.new_name = rename_buf_;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90.0f, 30.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (open_delete_popup_) {
        ImGui::OpenPopup("##QivDeletePopup");
        open_delete_popup_ = false;
    }
    if (ImGui::BeginPopupModal("##QivDeletePopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete instance '%s' and its userdata disk?", delete_target_name_.c_str());
        ImGui::TextDisabled("This action permanently removes the instance's userdata.ext4.img.");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.82f, 0.16f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.12f, 0.12f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("Delete Permanently", ImVec2(150.0f, 30.0f))) {
            state.pending_ui_action.kind = HudUiActionKind::DeleteInstance;
            state.pending_ui_action.target_instance_id = delete_target_id_;
            std::erase(batch_selected_ids_, delete_target_id_);
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(90.0f, 30.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void ImGuiOverlay::render_settings_view(HudState& state) {
    if (!state.settings_mode) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vp->WorkSize, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * sc, 14.0f * sc));
    constexpr ImGuiWindowFlags kSettingsRootFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    if (!ImGui::Begin("##QivStandaloneSettingsRoot", nullptr, kSettingsRootFlags)) {
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }

    static constexpr const char* kTabs[] = {
        "Performance",
        "Display",
        "Sound & Camera",
        "Disk",
        "Network",
        "Model",
        "Google Play",
        "Shortcuts",
        "Location",
        "Developer options",
    };
    static constexpr int kTabCount = static_cast<int>(std::size(kTabs));
    settings_tab_ = std::clamp(settings_tab_, 0, kTabCount - 1);

    const float cur_modal_w = ImGui::GetWindowWidth();
    const bool compact_tabs = should_use_compact_settings_tabs(cur_modal_w, sc);
    const float footer_h = 48.0f * sc;

    if (compact_tabs) {
        if (ImGui::BeginTabBar("##SettingsCompactTabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
            for (int i = 0; i < kTabCount; ++i) {
                if (ImGui::BeginTabItem(kTabs[i])) {
                    settings_tab_ = i;
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }
    } else {
        // Left Navigation Sidebar.
        ImGui::BeginChild("##SettingsSidebar", ImVec2(176.0f * sc, -footer_h), ImGuiChildFlags_None);
        for (int i = 0; i < kTabCount; ++i) {
            const bool selected = (settings_tab_ == i);
            if (selected) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    ImVec2(p.x, p.y + 5.0f * sc),
                    ImVec2(p.x + 3.5f * sc, p.y + 27.0f * sc),
                    IM_COL32(37, 99, 235, 255), 2.0f);
            }
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6.0f * sc);
            if (ImGui::Selectable(kTabs[i], selected, 0, ImVec2(160.0f * sc, 32.0f * sc))) {
                settings_tab_ = i;
            }
        }
        ImGui::EndChild();
        ImGui::SameLine(0.0f, 14.0f * sc);
    }

    // Right Card-Row Content Pane (every setting card auto-resizes vertically for crisp DPI scaling).
    ImGui::BeginChild("##SettingsContent", ImVec2(0.0f, -footer_h), ImGuiChildFlags_None);
    const float pane_w = ImGui::GetContentRegionAvail().x;
    if (fonts_.title != nullptr) {
        ImGui::PushFont(fonts_.title);
    }
    ImGui::TextUnformatted(kTabs[settings_tab_]);
    if (fonts_.title != nullptr) {
        ImGui::PopFont();
    }
    ImGui::Spacing();

    auto& d = state.settings_draft;
    if (res_edit_instance_id_ != d.instance_id) {
        res_w_edit_ = static_cast<int>(d.width);
        res_h_edit_ = static_cast<int>(d.height);
        res_edit_instance_id_ = d.instance_id;
    }

    if (settings_tab_ == 0) {
        // Performance (preset selector + independent CPU/RAM/Storage/Renderer/GPU controls).
        if (begin_setting_card("##PerfRenderer", sc)) {
            ImGui::TextUnformatted("Graphics Rendering Mode");
            ImGui::TextWrapped("Zero-copy DXGI <-> Vulkan 1.3 + GLES 3.2 / ANGLE D3D11 ES 3.0 / Software WARP pipeline.");
            const auto gfx_opts = gfx_backend_options();
            int gfx_idx = gfx_backend_option_index(d.gfx_backend);
            std::array<const char*, 4> gfx_labels{};
            for (size_t i = 0u; i < gfx_opts.size() && i < gfx_labels.size(); ++i) {
                gfx_labels[i] = gfx_opts[i].label;
            }
            const int gfx_count = static_cast<int>(std::min(gfx_opts.size(), gfx_labels.size()));
            ImGui::SetNextItemWidth(std::max(120.0f * sc, std::min(300.0f * sc, pane_w - 32.0f * sc)));
            if (ImGui::Combo("##gfxbackend", &gfx_idx, gfx_labels.data(), gfx_count)) {
                d.gfx_backend = gfx_backend_value_for_index(gfx_idx);
                d.dirty = true;
            }
            const AutoGfxRecommendation auto_rec = classify_dxgi_adapter_for_auto(
                state.adapter, state.hardware.prefer_angle_auto);
            const std::string adapter_name = wide_to_utf8(state.adapter.description);
            if (state.adapter.is_software && d.gfx_backend == "software") {
                ImGui::TextDisabled("Active: %s (Software WARP)",
                                    adapter_name.empty() ? "Microsoft Basic Render Driver" : adapter_name.c_str());
            } else {
                const char* auto_label = auto_rec.target_label;
                if (auto_rec.target == AutoGfxTarget::Vulkan) {
                    auto_label = qiv::gfx::kDefaultAutoSelectsVulkan
                        ? "Vulkan 1.3 + GLES 3.2 (ANGLE D3D11 fallback)"
                        : "ANGLE D3D11 (Vulkan is opt-in preview)";
                }
                ImGui::TextDisabled(
                    "Detected: %s -> Auto selects %s",
                    adapter_name.empty() ? "Unknown GPU" : adapter_name.c_str(),
                    auto_label);
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##PerfTier", sc)) {
            const HostResourceLimits host_lim = compute_host_resource_limits(
                state.hardware.host_ram_bytes, state.hardware.logical_cpus);
            ImGui::TextUnformatted("Performance Settings");
            ImGui::TextWrapped(
                "Pick a balanced CPU / RAM / Storage tier or customize each parameter freely below.");
            const auto presets = performance_presets();
            int cur_perf = static_cast<int>(presets.size()); // Custom
            for (size_t i = 0u; i < presets.size(); ++i) {
                if (d.vcpus == presets[i].vcpus &&
                    d.ram_mb == presets[i].ram_mb &&
                    d.storage_gb == presets[i].storage_gb) {
                    cur_perf = static_cast<int>(i);
                    break;
                }
            }
            const char* cur_preview = (cur_perf < static_cast<int>(presets.size()))
                                          ? presets[static_cast<size_t>(cur_perf)].label
                                          : "Custom";
            ImGui::SetNextItemWidth(std::min(360.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::BeginCombo("##PerfPresetCombo", cur_preview)) {
                for (size_t i = 0u; i < presets.size(); ++i) {
                    const bool exceeds_host =
                        (presets[i].vcpus > host_lim.max_vcpus || presets[i].ram_mb > host_lim.max_ram_mb);
                    const bool is_sel = (cur_perf == static_cast<int>(i));
                    ImGui::BeginDisabled(exceeds_host);
                    if (ImGui::Selectable(presets[i].label, is_sel)) {
                        d.vcpus = std::clamp(presets[i].vcpus, 1u, host_lim.max_vcpus);
                        d.ram_mb = std::clamp(presets[i].ram_mb, 1024u, host_lim.max_ram_mb);
                        d.profile_name = (d.ram_mb < 3072u) ? "low" : "desktop";
                        d.storage_gb = std::max(std::max(d.min_storage_gb, 4u), presets[i].storage_gb);
                        d.dirty = true;
                    }
                    ImGui::EndDisabled();
                    if (exceeds_host && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("Exceeds host ceiling (max %u cores, %u GB RAM)",
                                          host_lim.max_vcpus, std::max(1u, host_lim.max_ram_mb / 1024u));
                    }
                    if (is_sel) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                const bool custom_sel = (cur_perf == static_cast<int>(presets.size()));
                if (ImGui::Selectable("Custom", custom_sel)) {
                    // Keep current custom values.
                }
                ImGui::EndCombo();
            }

            ImGui::Spacing();
            ImGui::Text("CPU Cores (1-%u allowed on this %u-thread host)",
                        host_lim.max_vcpus, state.hardware.logical_cpus);
            int vcpus = static_cast<int>(std::clamp(d.vcpus, 1u, host_lim.max_vcpus));
            ImGui::SetNextItemWidth(std::min(220.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::SliderInt("##vcpus", &vcpus, 1, static_cast<int>(host_lim.max_vcpus), "%d Cores")) {
                d.vcpus = static_cast<uint32_t>(vcpus);
                d.dirty = true;
            }

            ImGui::Spacing();
            const uint32_t max_ram_gb = std::max(1u, host_lim.max_ram_mb / 1024u);
            ImGui::Text("Memory (RAM — max %u GB on %.0f GB host)",
                        max_ram_gb,
                        static_cast<double>(state.hardware.host_ram_bytes) / (1024.0 * 1024.0 * 1024.0));
            static constexpr uint32_t kRamPills[] = {1u, 2u, 4u, 6u, 8u, 12u};
            for (size_t i = 0u; i < std::size(kRamPills); ++i) {
                if (i > 0u) {
                    ImGui::SameLine(0.0f, 6.0f * sc);
                }
                const bool over_host = (kRamPills[i] * 1024u > host_lim.max_ram_mb);
                ImGui::BeginDisabled(over_host);
                char lbl[24]{};
                std::snprintf(lbl, sizeof(lbl), "%u GB##ram%zu", kRamPills[i], i);
                const bool active = (d.ram_mb == kRamPills[i] * 1024u);
                if (active ? primary_accent_button(lbl, ImVec2(50.0f * sc, 26.0f * sc))
                           : ImGui::Button(lbl, ImVec2(50.0f * sc, 26.0f * sc))) {
                    d.ram_mb = kRamPills[i] * 1024u;
                    d.profile_name = (d.ram_mb < 3072u) ? "low" : "desktop";
                    d.dirty = true;
                }
                ImGui::EndDisabled();
                if (over_host && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Exceeds available host RAM ceiling (%u GB max)", max_ram_gb);
                }
            }
            int ram_gb = std::clamp(
                static_cast<int>((d.ram_mb + 512u) / 1024u), 1, static_cast<int>(max_ram_gb));
            ImGui::SetNextItemWidth(std::min(220.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::SliderInt("##ram", &ram_gb, 1, static_cast<int>(max_ram_gb), "%d GB (Custom)")) {
                d.ram_mb = static_cast<uint32_t>(ram_gb) * 1024u;
                d.profile_name = (d.ram_mb < 3072u) ? "low" : "desktop";
                d.dirty = true;
            }

            ImGui::Spacing();
            ImGui::TextUnformatted("Internal Storage (ROM — Sparse Grow-Only)");
            const uint32_t floor_gb = std::max(4u, d.min_storage_gb);
            static constexpr uint32_t kRomPills[] = {64u, 128u, 256u};
            for (size_t i = 0u; i < std::size(kRomPills); ++i) {
                if (i > 0u) {
                    ImGui::SameLine(0.0f, 6.0f * sc);
                }
                const bool too_small = (kRomPills[i] < floor_gb);
                ImGui::BeginDisabled(too_small);
                char lbl[28]{};
                std::snprintf(lbl, sizeof(lbl), "%u GB##rom%zu", kRomPills[i], i);
                const bool active = (d.storage_gb == kRomPills[i]);
                if (active ? primary_accent_button(lbl, ImVec2(68.0f * sc, 26.0f * sc))
                           : ImGui::Button(lbl, ImVec2(68.0f * sc, 26.0f * sc))) {
                    d.storage_gb = kRomPills[i];
                    d.dirty = true;
                }
                ImGui::EndDisabled();
                if (too_small && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Grow-only: existing userdata requires at least %u GB", floor_gb);
                }
            }
            int rom_gb = static_cast<int>(std::clamp(d.storage_gb, floor_gb, 256u));
            ImGui::SetNextItemWidth(std::min(220.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::SliderInt("##rom", &rom_gb, static_cast<int>(floor_gb), 256, "%d GB")) {
                d.storage_gb = static_cast<uint32_t>(rom_gb);
                d.dirty = true;
            }
            ImGui::TextDisabled(
                "Allocated on SSD: %.1f MiB / %u GB sparse (grow-only preserves Gmail & apps).",
                bytes_to_mib(d.storage_allocated_bytes),
                d.storage_gb);
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##PerfGpuMem", sc)) {
            ImGui::TextUnformatted("Graphics & Memory Optimization");
            if (ImGui::Checkbox("Force use of discrete graphics card (High Performance GPU)",
                                &d.prefer_discrete_gpu)) {
                d.dirty = true;
            }
            if (ImGui::Checkbox("Smart memory optimization (Automatic WHPX slab reclaim)",
                                &d.smart_memory_opt)) {
                d.dirty = true;
            }
            ImGui::Spacing();
            ImGui::TextUnformatted("Disk Shader Cache Cap");
            int cache_idx = 1;
            if (d.shader_cache_max_mb <= 128u) {
                cache_idx = 0;
            } else if (d.shader_cache_max_mb >= 512u) {
                cache_idx = 2;
            }
            if (ImGui::RadioButton("128 MiB", &cache_idx, 0)) {
                d.shader_cache_max_mb = 128u;
                d.dirty = true;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("256 MiB", &cache_idx, 1)) {
                d.shader_cache_max_mb = 256u;
                d.dirty = true;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("512 MiB", &cache_idx, 2)) {
                d.shader_cache_max_mb = 512u;
                d.dirty = true;
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 1) {
        // Display (categorized Tablet / Phone / UltraWide / Custom presets + 60/90/120/144 Hz).
        if (begin_setting_card("##DispRes", sc)) {
            ImGui::TextUnformatted("Resolution & Orientation");
            ImGui::TextWrapped("Dynamic Android HWC3 panel mode (applied cleanly on restart).");
            const auto disp_list = display_presets();
            int matched_idx = -1;
            for (size_t i = 0u; i < disp_list.size(); ++i) {
                if (d.width == disp_list[i].width && d.height == disp_list[i].height) {
                    matched_idx = static_cast<int>(i);
                    break;
                }
            }
            const char* res_preview = (matched_idx >= 0)
                                          ? disp_list[static_cast<size_t>(matched_idx)].label
                                          : "Custom";
            ImGui::SetNextItemWidth(std::min(280.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::BeginCombo("##respreset", res_preview)) {
                auto draw_category = [&](const char* heading, DisplayCategory cat) {
                    ImGui::SeparatorText(heading);
                    for (size_t i = 0u; i < disp_list.size(); ++i) {
                        if (disp_list[i].category != cat) {
                            continue;
                        }
                        const bool sel = (matched_idx == static_cast<int>(i));
                        if (ImGui::Selectable(disp_list[i].label, sel)) {
                            d.width = disp_list[i].width;
                            d.height = disp_list[i].height;
                            d.dpi = d.auto_dpi
                                        ? compute_recommended_android_dpi(d.width, d.height)
                                        : disp_list[i].dpi;
                            res_w_edit_ = static_cast<int>(d.width);
                            res_h_edit_ = static_cast<int>(d.height);
                            d.dirty = true;
                        }
                        if (sel) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                };
                draw_category("Tablet (Landscape)", DisplayCategory::Tablet);
                draw_category("Phone (Portrait)", DisplayCategory::Phone);
                draw_category("UltraWide", DisplayCategory::UltraWide);
                ImGui::Separator();
                if (ImGui::Selectable("Custom", matched_idx < 0)) {
                    // Manual W/H below.
                }
                ImGui::EndCombo();
            }
            if (pane_w >= 490.0f * sc) {
                ImGui::SameLine();
            }
            if (ImGui::Button("Swap Portrait / Landscape")) {
                std::swap(d.width, d.height);
                if (d.auto_dpi) {
                    d.dpi = compute_recommended_android_dpi(d.width, d.height);
                }
                res_w_edit_ = static_cast<int>(d.width);
                res_h_edit_ = static_cast<int>(d.height);
                d.dirty = true;
            }

            // Stage manual resolution typing and clamp only on Enter / focus-blur / Save.
            ImGui::SetNextItemWidth(104.0f * sc);
            const bool w_enter = ImGui::InputInt("W##resw", &res_w_edit_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
            if (w_enter || ImGui::IsItemDeactivatedAfterEdit()) {
                d.width = clamp_even_resolution(res_w_edit_);
                res_w_edit_ = static_cast<int>(d.width);
                if (d.auto_dpi) {
                    d.dpi = compute_recommended_android_dpi(d.width, d.height);
                }
                d.dirty = true;
            }
            ImGui::SameLine(0.0f, 12.0f * sc);
            ImGui::SetNextItemWidth(104.0f * sc);
            const bool h_enter = ImGui::InputInt("H##resh", &res_h_edit_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
            if (h_enter || ImGui::IsItemDeactivatedAfterEdit()) {
                d.height = clamp_even_resolution(res_h_edit_);
                res_h_edit_ = static_cast<int>(d.height);
                if (d.auto_dpi) {
                    d.dpi = compute_recommended_android_dpi(d.width, d.height);
                }
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##DispDpiHz", sc)) {
            ImGui::TextUnformatted("Display Density (DPI) & FPS Settings");
            if (ImGui::Checkbox("Auto-DPI (Recommended standard 320 / 420 / 480 buckets)", &d.auto_dpi)) {
                if (d.auto_dpi) {
                    d.dpi = compute_recommended_android_dpi(d.width, d.height);
                }
                d.dirty = true;
            }
            int dpi_val = static_cast<int>(std::clamp(d.dpi, 160u, 640u));
            ImGui::SetNextItemWidth(std::min(200.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::SliderInt("##dpi", &dpi_val, 160, 640, "%d DPI")) {
                d.dpi = static_cast<uint32_t>(dpi_val);
                d.auto_dpi = false;
                d.dirty = true;
            }
            ImGui::Spacing();
            ImGui::TextUnformatted("Maximum FPS");
            static constexpr uint32_t kFpsValues[] = {15u, 30u, 60u, 90u, 120u, 144u, 165u, 240u};
            auto format_fps_lbl = [&](uint32_t fps, char* buf, size_t cap) {
                if (state.host_monitor_max_hz > 0u && fps == state.host_monitor_max_hz) {
                    std::snprintf(buf, cap, "%u (Monitor Max)", fps);
                } else {
                    std::snprintf(buf, cap, "%u", fps);
                }
            };
            char fps_preview[32]{};
            format_fps_lbl(d.max_fps, fps_preview, sizeof(fps_preview));
            ImGui::SetNextItemWidth(std::min(220.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::BeginCombo("##maxfps", fps_preview)) {
                for (uint32_t val : kFpsValues) {
                    char opt_lbl[32]{};
                    format_fps_lbl(val, opt_lbl, sizeof(opt_lbl));
                    const bool sel = (d.max_fps == val);
                    if (ImGui::Selectable(opt_lbl, sel)) {
                        d.max_fps = val;
                        d.refresh_hz = (val >= 60u) ? val : 60u;
                        d.dirty = true;
                    }
                    if (sel) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::Checkbox("Show FPS counter (compact viewport corner badge)", &d.show_fps_overlay)) {
                d.dirty = true;
            }
            if (ImGui::Checkbox("Vertical sync (VSync / VRR tearing off)", &d.vsync)) {
                d.dirty = true;
            }
            if (ImGui::Checkbox("Idle / AFK FPS reduction (reduce FPS after 60 s idle)", &d.idle_fps_reduction_enabled)) {
                d.dirty = true;
            }
            ImGui::BeginDisabled(!d.idle_fps_reduction_enabled);
            static constexpr uint32_t kIdleFpsValues[] = {10u, 15u, 30u};
            int idle_idx = 1;
            for (int i = 0; i < 3; ++i) {
                if (d.idle_fps_limit == kIdleFpsValues[i]) {
                    idle_idx = i;
                    break;
                }
            }
            ImGui::TextDisabled("Idle / AFK FPS target:");
            for (int i = 0; i < 3; ++i) {
                ImGui::SameLine();
                char ilbl[24]{};
                std::snprintf(ilbl, sizeof(ilbl), "%u FPS##idle", kIdleFpsValues[i]);
                if (ImGui::RadioButton(ilbl, &idle_idx, i)) {
                    d.idle_fps_limit = kIdleFpsValues[i];
                    d.dirty = true;
                }
            }
            ImGui::EndDisabled();
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##DispWindowPrefs", sc)) {
            ImGui::TextUnformatted("Window & Cursor Preferences (Applies Live)");
            bool dark = state.dark_theme;
            if (ImGui::Checkbox("Dark Theme (Synced across Manager, Settings & Emulators)", &dark)) {
                state.dark_theme = dark;
                state.pending_ui_action.kind = HudUiActionKind::ToggleTheme;
            }
            if (ImGui::Checkbox("Remember window position and size", &d.remember_window_geometry)) {
                d.dirty = true;
            }
            if (ImGui::Checkbox("Use QivPlayer custom cursor inside Android viewport", &d.custom_cursor)) {
                d.dirty = true;
            }
            if (ImGui::Checkbox("Show Right Quick-Tool Dock", &d.show_right_dock)) {
                d.dirty = true;
            }
            if (ImGui::Checkbox("Always on Top", &d.always_on_top)) {
                d.dirty = true;
            }
            ImGui::TextDisabled("Tip: Use F11 or the emulator '...' menu for Borderless Fullscreen.");
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 2) {
        // Sound & Camera
        if (begin_setting_card("##SoundEnable", sc)) {
            ImGui::TextUnformatted("Sound");
            ImGui::TextDisabled("Low-latency paravirtual WASAPI playback & microphone capture.");
            ImGui::Spacing();
            if (ImGui::Checkbox("Disable system sound##audio_disabled", &d.audio_disabled)) {
                d.dirty = true;
            }
            ImGui::TextDisabled(
                "Ideal for multi-instance use. Disables virtual audio hardware on next boot to reduce CPU usage; "
                "volume controls will not work.");
            ImGui::Spacing();

            ImGui::BeginDisabled(d.audio_disabled);
            if (ImGui::Checkbox("Auto-mute when minimized##audio_auto_mute", &d.audio_auto_mute_minimized)) {
                d.dirty = true;
            }
            ImGui::TextDisabled("Recommended when minimized for idle use to avoid sound disturbances.");
            ImGui::Spacing();
            if (ImGui::Checkbox("Speaker audio enabled (unmuted)##audio", &d.audio_enabled)) {
                d.dirty = true;
            }
            ImGui::Spacing();

            // Microphone selector
            ImGui::TextUnformatted("Microphone");
            std::string mic_preview = "Main audio input device";
            if (!d.audio_input_device_id.empty() && d.audio_input_device_id != "default") {
                bool found = false;
                for (const auto& ep : state.host_audio_inputs) {
                    if (ep.id == d.audio_input_device_id) {
                        mic_preview = ep.name;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    mic_preview = "Disconnected input (falls back to default)";
                }
            }
            ImGui::SetNextItemWidth(std::max(120.0f * sc, std::min(300.0f * sc, pane_w - 150.0f * sc)));
            if (ImGui::BeginCombo("##micendpoint", mic_preview.c_str())) {
                if (ImGui::Selectable("Main audio input device##mic_def",
                                      d.audio_input_device_id.empty() || d.audio_input_device_id == "default")) {
                    d.audio_input_device_id = "default";
                    d.dirty = true;
                }
                for (const auto& ep : state.host_audio_inputs) {
                    const std::string lbl = ep.name + "##mic_" + ep.id;
                    if (ImGui::Selectable(lbl.c_str(), d.audio_input_device_id == ep.id)) {
                        d.audio_input_device_id = ep.id;
                        d.dirty = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine(0.0f, 8.0f * sc);
            if (ImGui::Button("Refresh Audio", ImVec2(128.0f * sc, 26.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::RefreshAudioDevices;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
            }
            ImGui::Spacing();

            // Speaker selector
            ImGui::TextUnformatted("Speaker");
            std::string spk_preview = "Main audio output device";
            if (!d.audio_output_device_id.empty() && d.audio_output_device_id != "default") {
                bool found = false;
                for (const auto& ep : state.host_audio_outputs) {
                    if (ep.id == d.audio_output_device_id) {
                        spk_preview = ep.name;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    spk_preview = "Disconnected output (falls back to default)";
                }
            }
            ImGui::SetNextItemWidth(std::max(120.0f * sc, std::min(300.0f * sc, pane_w - 32.0f * sc)));
            if (ImGui::BeginCombo("##spkendpoint", spk_preview.c_str())) {
                if (ImGui::Selectable("Main audio output device##spk_def",
                                      d.audio_output_device_id.empty() || d.audio_output_device_id == "default")) {
                    d.audio_output_device_id = "default";
                    d.dirty = true;
                }
                for (const auto& ep : state.host_audio_outputs) {
                    const std::string lbl = ep.name + "##spk_" + ep.id;
                    if (ImGui::Selectable(lbl.c_str(), d.audio_output_device_id == ep.id)) {
                        d.audio_output_device_id = ep.id;
                        d.dirty = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##CameraSourceCard", sc)) {
            ImGui::TextUnformatted("Virtual Camera & Host Webcam (Applies Live)");
            ImGui::TextWrapped(
                "Host webcam or screen region is captured ONLY while an Android app actively opens the camera (0%% idle CPU).");

            std::string cam_preview = "Auto Webcam (Default)";
            if (d.camera_source == "virtual") {
                cam_preview = "AOSP Virtual Scene";
            } else if (d.camera_source == "screen_region") {
                cam_preview = "Screen Region (Virtual Camera)";
            } else if (d.camera_source == "image_file") {
                cam_preview = "Image / QR Code File";
            } else if (d.camera_source == "video_file") {
                cam_preview = "Video File (MP4)";
            } else if (d.camera_source.starts_with("webcam:")) {
                const std::string_view want_id = std::string_view(d.camera_source).substr(7u);
                bool found = false;
                for (const auto& cam : state.host_webcams) {
                    if (cam.id == want_id) {
                        cam_preview = cam.name;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    cam_preview = "Unplugged Webcam (" + std::string(want_id) + ")";
                }
            }

            ImGui::SetNextItemWidth(std::max(120.0f * sc, std::min(300.0f * sc, pane_w - 150.0f * sc)));
            if (ImGui::BeginCombo("##camerasource", cam_preview.c_str())) {
                if (ImGui::Selectable("Auto Webcam (Default)", d.camera_source == "auto_webcam" || d.camera_source.empty())) {
                    d.camera_source = "auto_webcam";
                    d.dirty = true;
                }
                for (const auto& cam : state.host_webcams) {
                    const std::string tok = "webcam:" + cam.id;
                    const std::string lbl = cam.name + "##scam_" + cam.id;
                    if (ImGui::Selectable(lbl.c_str(), d.camera_source == tok)) {
                        d.camera_source = tok;
                        d.dirty = true;
                    }
                }
                if (ImGui::Selectable("Screen Region (Virtual Camera)", d.camera_source == "screen_region")) {
                    d.camera_source = "screen_region";
                    d.dirty = true;
                }
                if (ImGui::Selectable("Image / QR Code File", d.camera_source == "image_file")) {
                    d.camera_source = "image_file";
                    d.dirty = true;
                }
                if (ImGui::Selectable("Video File (MP4)", d.camera_source == "video_file")) {
                    d.camera_source = "video_file";
                    d.dirty = true;
                }
                if (ImGui::Selectable("AOSP Virtual Scene", d.camera_source == "virtual")) {
                    d.camera_source = "virtual";
                    d.dirty = true;
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine(0.0f, 8.0f * sc);
            if (ImGui::Button("Refresh Cameras", ImVec2(128.0f * sc, 26.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::RefreshCameras;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
            }
            if (d.camera_source == "image_file" || d.camera_source == "video_file") {
                const bool is_img = (d.camera_source == "image_file");
                ImGui::Spacing();
                ImGui::TextUnformatted(is_img ? "Image / QR Code File (PNG/JPG/BMP, <= 32 MiB)"
                                              : "Looping Video File (MP4/MOV/MKV/WMV, <= 2 GiB)");
                char media_buf[513]{};
                copy_str_to_buf(media_buf, sizeof(media_buf), d.camera_media_path);
                ImGui::SetNextItemWidth(std::max(140.0f * sc, pane_w - 132.0f * sc));
                if (ImGui::InputText("##cam_media_path", media_buf, sizeof(media_buf))) {
                    d.camera_media_path = media_buf;
                    d.dirty = true;
                }
                ImGui::SameLine(0.0f, 8.0f * sc);
                if (ImGui::Button("Browse...##cam_media_browse", ImVec2(96.0f * sc, 26.0f * sc))) {
                    state.pending_ui_action.kind = is_img
                                                       ? HudUiActionKind::BrowseCameraImageFile
                                                       : HudUiActionKind::BrowseCameraVideoFile;
                    state.pending_ui_action.target_instance_id =
                        d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                }
                if (d.camera_media_path.empty()) {
                    ImGui::TextDisabled("Select a file to inject into the virtual camera (falls back to Virtual Scene if empty).");
                } else {
                    ImGui::TextDisabled(
                        is_img ? "Square QR codes are letterboxed cleanly so all 4 finder corners stay readable."
                               : "Video decodes via Windows Media Foundation and loops cleanly while camera is open.");
                }
            } else if (state.host_webcams.empty()) {
                ImGui::TextDisabled("No physical host webcam detected — Auto falls back cleanly to AOSP Virtual Scene.");
            } else {
                ImGui::TextDisabled("Detected %zu host webcam(s) ready for on-demand capture.",
                                    state.host_webcams.size());
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 3) {
        // Disk
        if (begin_setting_card("##DiskCleanupCard", sc)) {
            ImGui::TextUnformatted("Sparse Userdata Disk Optimization");
            ImGui::Text(
                "Current disk: %.1f MiB used on host SSD / %u GB virtual capacity (NTFS sparse)",
                bytes_to_mib(d.storage_allocated_bytes),
                d.storage_gb);
            ImGui::TextDisabled("Trigger Android fstrim to reclaim unused blocks inside userdata.ext4.img.");
            if (ImGui::Button("Run Disk Cleanup", ImVec2(156.0f * sc, 30.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::DiskCleanup;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 4) {
        // Network
        if (begin_setting_card("##NetModeCard", sc)) {
            ImGui::TextUnformatted("Network Transport Mode");
            ImGui::TextDisabled("Virtual Wi-Fi (recommended) or direct Ethernet bridge.");
            int mode_idx = (d.net_mode == "ethernet") ? 1 : 0;
            const char* modes[] = { "Virtual Wi-Fi", "Ethernet (eth0)" };
            ImGui::SetNextItemWidth(190.0f * sc);
            if (ImGui::Combo("##netmode", &mode_idx, modes, 2)) {
                d.net_mode = (mode_idx == 1) ? "ethernet" : "wifi";
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##WifiSsidCard", sc)) {
            ImGui::TextUnformatted("Virtual Wi-Fi SSID");
            ImGui::TextDisabled("Shown in Android Settings -> Network & internet (1..32 ASCII chars).");
            char ssid_buf[40]{};
            copy_str_to_buf(ssid_buf, sizeof(ssid_buf), d.wifi_ssid);
            ImGui::SetNextItemWidth(260.0f * sc);
            if (ImGui::InputText("##wifissid", ssid_buf, sizeof(ssid_buf))) {
                d.wifi_ssid = ssid_buf;
                d.dirty = true;
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 5) {
        // Model (curated Device Model catalog + non-forced suggestions + Edit modal + SIM + GPU Model).
        const bool presets_allowed = qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
        if (begin_setting_card("##ModelDeviceCard", sc)) {
            ImGui::TextUnformatted("Device Model & Identity");
            static constexpr const char* kPresetTrademarkNotice =
                "Device and GPU presets are simulated compatibility profiles referencing existing hardware. "
                "They do not represent genuine physical devices or guarantee equivalent hardware performance. "
                "Samsung, OnePlus, Xiaomi, Qualcomm, Adreno and other third-party trademarks belong to their "
                "respective owners. QivPlayer is not affiliated with or endorsed by these companies.";
            ImGui::TextWrapped("%s", kPresetTrademarkNotice);
            ImGui::Spacing();
            if constexpr (qiv::app::kIdentityPolicy == qiv::app::IdentityPolicy::NeutralOnly) {
                ImGui::TextDisabled(
                    "Neutral-only build policy active: Android boots with QivPlayer hardware identity only.");
            } else if constexpr (qiv::app::kIdentityPolicy == qiv::app::IdentityPolicy::PresetsOptIn) {
                if (ImGui::Checkbox(
                        "Activate Device & GPU Identity Overrides (Compatibility Testing)##OptInIdentity",
                        &d.identity_overrides_enabled)) {
                    d.dirty = true;
                }
                ImGui::TextWrapped(
                    "%s",
                    d.identity_overrides_enabled
                        ? "Active on next boot: applies selected ro.product.* and GPU compatibility profile strings "
                          "while preserving QivPlayer's genuine AOSP ro.build.fingerprint."
                        : "Inactive (default): Android boots with neutral QivPlayer identity while retaining your "
                          "selected reference profile. Check above or select a preset to opt in.");
            }
            ImGui::Spacing();

            ImGui::BeginDisabled(!presets_allowed);
            const auto models = qiv::app::device_model_presets();
            const auto* cur_preset = qiv::app::find_device_model_preset(d.model_preset_id);
            const char* model_preview = (cur_preset != nullptr) ? cur_preset->display_name : "Custom";
            ImGui::SetNextItemWidth(std::min(300.0f * sc, pane_w - 110.0f * sc));
            if (ImGui::BeginCombo("##DeviceModelCombo", model_preview)) {
                auto draw_model_group = [&](const char* heading, qiv::app::GpuPresetTier tier_filter) {
                    bool drew_header = false;
                    for (const auto& m : models) {
                        if (m.gpu_tier != tier_filter) {
                            continue;
                        }
                        if (!drew_header) {
                            ImGui::SeparatorText(heading);
                            drew_header = true;
                        }
                        const bool is_sel = (d.model_preset_id == m.id);
                        if (ImGui::Selectable(m.display_name, is_sel)) {
                            // Auto-syncs editable display_name; NEVER forces RAM/ROM/CPU/GPU!
                            apply_device_model_preset_to_draft(d, m.id);
                        }
                        if (is_sel) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                };
                draw_model_group("High Tier (Adreno 840)", qiv::app::GpuPresetTier::High);
                draw_model_group("Medium Tier (Adreno 740)", qiv::app::GpuPresetTier::Medium);
                draw_model_group("Low Tier (Adreno 710)", qiv::app::GpuPresetTier::Low);
                ImGui::Separator();
                const bool custom_sel = (cur_preset == nullptr);
                if (ImGui::Selectable("Custom", custom_sel)) {
                    d.model_preset_id = "custom";
                    d.identity_overrides_enabled = presets_allowed;
                    d.dirty = true;
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ImGui::Button("Edit...##EditModel", ImVec2(76.0f * sc, 0.0f))) {
                copy_str_to_buf(edit_brand_buf_, sizeof(edit_brand_buf_), d.device_brand);
                copy_str_to_buf(edit_mfg_buf_, sizeof(edit_mfg_buf_), d.device_manufacturer);
                copy_str_to_buf(edit_model_buf_, sizeof(edit_model_buf_), d.device_model);
                copy_str_to_buf(edit_code_buf_, sizeof(edit_code_buf_), d.device_code);
                open_custom_model_popup_ = true;
            }
            ImGui::EndDisabled();

            ImGui::Spacing();
            ImGui::TextDisabled("Brand: %s   |   Manufacturer: %s",
                                d.device_brand.c_str(), d.device_manufacturer.c_str());
            ImGui::TextDisabled("Model: %s   |   Device Code: %s",
                                d.device_model.c_str(), d.device_code.c_str());

            if (cur_preset != nullptr) {
                ImGui::Spacing();
                ImGui::TextWrapped("Verified Real Hardware: %s", cur_preset->real_specs);
                ImGui::TextDisabled(
                    "Optional 1-click suggestions (never forces your current RAM, Storage, or GPU):");
                for (size_t t = 0u; t < cur_preset->recommended_tier_count; ++t) {
                    const auto& tier = cur_preset->recommended_tiers[t];
                    if (t > 0u && pane_w >= 520.0f * sc) {
                        ImGui::SameLine(0.0f, 6.0f * sc);
                    }
                    char chip[80]{};
                    std::snprintf(chip, sizeof(chip), "Apply %s##rec%zu", tier.label, t);
                    if (ImGui::SmallButton(chip)) {
                        const auto host_lim = compute_host_resource_limits(
                            state.hardware.host_ram_bytes, state.hardware.logical_cpus);
                        apply_recommended_tier_to_draft(d, tier, host_lim);
                    }
                }
                if (const auto* rec_gpu = qiv::app::find_gpu_model_preset(cur_preset->default_gpu_preset_id);
                    rec_gpu != nullptr) {
                    char gchip[96]{};
                    std::snprintf(gchip, sizeof(gchip), "Apply Recommended GPU: %s##recgpu", rec_gpu->display_name);
                    if (ImGui::SmallButton(gchip)) {
                        apply_gpu_preset_to_draft(d, rec_gpu->id);
                    }
                }
            }

            ImGui::Spacing();
            ImGui::TextUnformatted("Friendly Device Name");
            char name_buf[qiv::app::kMaxBootIdentityShortLen + 1u]{};
            copy_str_to_buf(name_buf, sizeof(name_buf), d.display_name);
            ImGui::SetNextItemWidth(std::min(260.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::InputText("##devname", name_buf, sizeof(name_buf))) {
                d.display_name = name_buf;
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##ModelGpuCard", sc)) {
            ImGui::TextUnformatted("GPU Model (OpenGL ES & Vulkan String)");
            ImGui::TextDisabled("Controls GL_VENDOR / GL_RENDERER and Vulkan physical deviceName when overrides are active.");
            ImGui::BeginDisabled(!presets_allowed);
            const auto gpus = qiv::app::gpu_model_presets();
            const auto* cur_gpu = qiv::app::find_gpu_model_preset(d.gpu_preset_id);
            const char* gpu_preview = (cur_gpu != nullptr) ? cur_gpu->display_name : "Custom";
            ImGui::SetNextItemWidth(std::max(120.0f * sc, std::min(300.0f * sc, pane_w - 32.0f * sc)));
            if (ImGui::BeginCombo("##GpuModelCombo", gpu_preview)) {
                ImGui::SeparatorText("GPU Tier");
                for (const auto& g : gpus) {
                    const bool sel = (d.gpu_preset_id == g.id);
                    if (ImGui::Selectable(g.display_name, sel)) {
                        apply_gpu_preset_to_draft(d, g.id);
                    }
                    if (sel) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::Separator();
                if (ImGui::Selectable("Custom...", cur_gpu == nullptr)) {
                    copy_str_to_buf(edit_gpu_vendor_buf_, sizeof(edit_gpu_vendor_buf_), d.gpu_vendor);
                    copy_str_to_buf(edit_gpu_renderer_buf_, sizeof(edit_gpu_renderer_buf_), d.gpu_renderer);
                    custom_gpu_error_ = false;
                    open_custom_gpu_popup_ = true;
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("Profile: %s / %s", d.gpu_vendor.c_str(), d.gpu_renderer.c_str());
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##SimCarrierCard", sc)) {
            ImGui::TextUnformatted("Virtual SIM, IMEI & Phone Number");
            static constexpr const char* kCarrierNames[] = { "T-Mobile", "ATT", "Verizon", "Vodafone" };
            static constexpr const char* kCarrierMcc[]   = { "310260",   "310410", "311480", "23415" };
            int cur_carrier = 0;
            for (int c = 0; c < 4; ++c) {
                if (d.carrier_name == kCarrierNames[c]) {
                    cur_carrier = c;
                    break;
                }
            }
            ImGui::SetNextItemWidth(std::min(200.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::Combo("Carrier##carrier", &cur_carrier, kCarrierNames, 4)) {
                d.carrier_name = kCarrierNames[cur_carrier];
                d.carrier_mcc_mnc = kCarrierMcc[cur_carrier];
                d.dirty = true;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("MCC/MNC: %s", d.carrier_mcc_mnc.c_str());

            char imei_buf[24]{};
            copy_str_to_buf(imei_buf, sizeof(imei_buf), d.imei);
            ImGui::SetNextItemWidth(std::min(190.0f * sc, pane_w - 130.0f * sc));
            if (ImGui::InputText("IMEI##imei", imei_buf, sizeof(imei_buf))) {
                d.imei = imei_buf;
                d.dirty = true;
            }
            ImGui::SameLine();
            if (ImGui::Button("Randomize##RandImei")) {
                d.imei = generate_random_luhn_imei();
                d.dirty = true;
            }

            char phone_buf[28]{};
            copy_str_to_buf(phone_buf, sizeof(phone_buf), d.phone_number);
            ImGui::SetNextItemWidth(std::min(190.0f * sc, pane_w - 130.0f * sc));
            if (ImGui::InputText("Phone Number##msisdn", phone_buf, sizeof(phone_buf))) {
                d.phone_number = phone_buf;
                d.dirty = true;
            }
        }
        ImGui::EndChild();

        if (open_custom_model_popup_) {
            ImGui::OpenPopup("Edit Device Identity##QivCustomModelPopup");
            open_custom_model_popup_ = false;
        }
        if (ImGui::BeginPopupModal("Edit Device Identity##QivCustomModelPopup", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Customize Boot-Time Android Device Identity");
            ImGui::TextDisabled("Allowed characters: A-Z, a-z, 0-9, spaces, '.', '_', '-', '+', '(', ')'");
            ImGui::Spacing();
            ImGui::SetNextItemWidth(240.0f * sc);
            ImGui::InputText("Brand", edit_brand_buf_, sizeof(edit_brand_buf_));
            ImGui::SetNextItemWidth(240.0f * sc);
            ImGui::InputText("Manufacturer", edit_mfg_buf_, sizeof(edit_mfg_buf_));
            ImGui::SetNextItemWidth(240.0f * sc);
            ImGui::InputText("Device Model", edit_model_buf_, sizeof(edit_model_buf_));
            ImGui::SetNextItemWidth(240.0f * sc);
            ImGui::InputText("Device Code", edit_code_buf_, sizeof(edit_code_buf_));
            ImGui::Spacing();
            if (primary_accent_button("Apply", ImVec2(100.0f * sc, 28.0f * sc))) {
                d.model_preset_id = "custom";
                d.device_brand = edit_brand_buf_;
                d.device_manufacturer = edit_mfg_buf_;
                d.device_model = edit_model_buf_;
                d.device_code = edit_code_buf_;
                d.identity_overrides_enabled = presets_allowed;
                d.dirty = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90.0f * sc, 28.0f * sc))) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (open_custom_gpu_popup_) {
            ImGui::OpenPopup("Custom GPU Identity##QivCustomGpuPopup");
            open_custom_gpu_popup_ = false;
        }
        if (ImGui::BeginPopupModal("Custom GPU Identity##QivCustomGpuPopup", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Report a Custom GPU Name to Android Apps");
            ImGui::TextDisabled("Identity only: it changes the reported strings, not speed or features.");
            ImGui::TextDisabled("Allowed characters: A-Z, a-z, 0-9, spaces, '.', '_', '-', '+', '(', ')'");
            ImGui::Spacing();
            ImGui::SetNextItemWidth(260.0f * sc);
            ImGui::InputText("Vendor", edit_gpu_vendor_buf_, sizeof(edit_gpu_vendor_buf_));
            ImGui::SetNextItemWidth(260.0f * sc);
            ImGui::InputText("Renderer", edit_gpu_renderer_buf_, sizeof(edit_gpu_renderer_buf_));
            if (custom_gpu_error_) {
                ImGui::TextColored(ImVec4(0.84f, 0.18f, 0.18f, 1.0f),
                                   "Fill in both fields with the allowed characters (vendor up to 32, renderer up to 48).");
            }
            ImGui::Spacing();
            if (primary_accent_button("Apply", ImVec2(100.0f * sc, 28.0f * sc))) {
                if (apply_custom_gpu_to_draft(d, edit_gpu_vendor_buf_, edit_gpu_renderer_buf_)) {
                    custom_gpu_error_ = false;
                    ImGui::CloseCurrentPopup();
                } else {
                    custom_gpu_error_ = true;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90.0f * sc, 28.0f * sc))) {
                custom_gpu_error_ = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    } else if (settings_tab_ == 6) {
        // Google Play
        if (begin_setting_card("##GmsSettingsCard", sc)) {
            ImGui::TextUnformatted("Google Play Integration \xE2\x80\x94 Experimental");
            ImGui::TextWrapped(
                "QivPlayer ships a clean AOSP base without proprietary Google applications or services. "
                "Experimental Google Play integration is restricted pending licensing verification.");
            ImGui::Spacing();
            if constexpr (!qiv::app::kExperimentalPlayFlowEnabled) {
                ImGui::TextColored(
                    ImVec4(0.84f, 0.45f, 0.10f, 1.0f),
                    "Disabled in public production builds pending licensing review.");
                ImGui::Spacing();
            }
            ImGui::BeginDisabled(!qiv::app::kExperimentalPlayFlowEnabled);
            if (primary_accent_button("Open Google Play Installer...", ImVec2(230.0f * sc, 30.0f * sc))) {
                state.gms.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                state.gms.enabled_for_instance = d.gms_enabled;
                state.gms.instance_gms_ever_booted = d.gms_ever_booted;
                state.show_gms_modal = true;
            }
            ImGui::EndDisabled();
            if (d.gms_enabled) {
                ImGui::SameLine();
                if (ImGui::Button("Disable for Instance", ImVec2(170.0f * sc, 30.0f * sc))) {
                    const std::string target_id =
                        d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                    if (d.gms_ever_booted) {
                        state.gms.target_instance_id = target_id;
                        state.show_gms_disable_confirm = true;
                    } else {
                        state.pending_ui_action.kind = HudUiActionKind::DisableGms;
                        state.pending_ui_action.target_instance_id = target_id;
                        state.pending_ui_action.wipe_userdata = false;
                    }
                }
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 7) {
        // Shortcuts
        if (begin_setting_card("##ShortcutsCard", sc)) {
            ImGui::TextUnformatted("Keyboard Shortcuts");
            ImGui::Spacing();
            ImGui::BulletText("F1  : Toggle FPS Aim Lock");
            ImGui::BulletText("F2  : Toggle Host Telemetry HUD");
            ImGui::BulletText("F11 : Toggle Borderless Fullscreen");
            ImGui::BulletText("F12 : Capture PNG Screenshot");
            ImGui::BulletText("Esc / Right-Click : Android Back");
            ImGui::BulletText("Home : Android Home");
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 8) {
        // Location (Privacy-First Virtual GNSS / GPS)
        if (begin_setting_card("##GnssPrivacyCard", sc)) {
            ImGui::TextUnformatted("Virtual GPS / GNSS Location (Applies Live)");
            ImGui::TextColored(
                ImVec4(0.15f, 0.45f, 0.85f, 1.0f),
                "Virtual location only \xE2\x80\x94 QivPlayer never reads your PC's real location.");
            ImGui::TextDisabled(
                "Zero idle CPU when no Android app requests GPS; changes take effect immediately without restarting.");
            ImGui::Spacing();
            if (primary_accent_button("Open Interactive Map Picker...##gnss_open_map", ImVec2(246.0f * sc, 30.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::OpenLocationPicker;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
            }
            ImGui::Spacing();
            if (ImGui::Checkbox(
                    "Auto-center map using approximate IP location (opt-in)##gnss_use_ip",
                    &d.gnss_use_ip_center)) {
                d.dirty = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Optional: runs an HTTPS IP geolocation lookup (get.geojs.io) only when the Map Picker opens.\n"
                    "Never queries Windows OS Location Services.");
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##GnssModeCoordsCard", sc)) {
            ImGui::TextUnformatted("Location Mode");
            int mode_idx = (d.gnss_mode == "gpx") ? 1 : 0;
            if (ImGui::RadioButton("Fixed Coordinates##gnss_fixed", &mode_idx, 0)) {
                d.gnss_mode = "fixed";
                d.dirty = true;
            }
            ImGui::SameLine(0.0f, 16.0f * sc);
            if (ImGui::RadioButton("GPX Route Playback##gnss_gpx", &mode_idx, 1)) {
                d.gnss_mode = "gpx";
                d.dirty = true;
            }
            ImGui::Spacing();

            const auto presets = qiv::gnss::city_presets();
            const auto* active_preset = qiv::gnss::find_city_preset(d.gnss_preset_id);
            const std::string preset_preview =
                (active_preset != nullptr) ? std::string(active_preset->label) : std::string("Custom Coordinates");
            ImGui::TextUnformatted("City Preset");
            ImGui::SetNextItemWidth(std::max(120.0f * sc, std::min(300.0f * sc, pane_w - 32.0f * sc)));
            if (ImGui::BeginCombo("##gnss_preset", preset_preview.c_str())) {
                for (const auto& p : presets) {
                    const bool selected = (d.gnss_preset_id == p.id);
                    const std::string item_lbl = std::string(p.label) + "##gnss_p_" + std::string(p.id);
                    if (ImGui::Selectable(item_lbl.c_str(), selected)) {
                        d.gnss_preset_id = std::string(p.id);
                        d.gnss_latitude = p.latitude_deg;
                        d.gnss_longitude = p.longitude_deg;
                        d.gnss_altitude_m = p.altitude_m;
                        d.dirty = true;
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::Separator();
                if (ImGui::Selectable("Custom Coordinates", active_preset == nullptr)) {
                    d.gnss_preset_id = "custom";
                    d.dirty = true;
                }
                ImGui::EndCombo();
            }
            ImGui::Spacing();

            double lat = std::isfinite(d.gnss_latitude) ? std::clamp(d.gnss_latitude, -90.0, 90.0) : 37.7749;
            double lon = std::isfinite(d.gnss_longitude) ? std::clamp(d.gnss_longitude, -180.0, 180.0) : -122.4194;
            double alt = std::isfinite(d.gnss_altitude_m) ? std::clamp(d.gnss_altitude_m, -500.0, 100000.0) : 16.0;
            const float coord_w = std::min(180.0f * sc, pane_w - 140.0f * sc);
            ImGui::SetNextItemWidth(coord_w);
            if (ImGui::InputDouble("Latitude (-90..90)##gnss_lat", &lat, 0.001, 0.1, "%.6f")) {
                d.gnss_latitude = std::clamp(lat, -90.0, 90.0);
                d.gnss_preset_id = "custom";
                d.dirty = true;
            }
            ImGui::SetNextItemWidth(coord_w);
            if (ImGui::InputDouble("Longitude (-180..180)##gnss_lon", &lon, 0.001, 0.1, "%.6f")) {
                d.gnss_longitude = std::clamp(lon, -180.0, 180.0);
                d.gnss_preset_id = "custom";
                d.dirty = true;
            }
            ImGui::SetNextItemWidth(coord_w);
            if (ImGui::InputDouble("Altitude (m)##gnss_alt", &alt, 1.0, 10.0, "%.1f")) {
                d.gnss_altitude_m = std::clamp(alt, -500.0, 100000.0);
                d.gnss_preset_id = "custom";
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##GnssGpxCard", sc)) {
            ImGui::TextUnformatted("GPX Route Playback (Optional)");
            char gpx_buf[513]{};
            copy_str_to_buf(gpx_buf, sizeof(gpx_buf), d.gnss_gpx_path);
            ImGui::SetNextItemWidth(std::max(140.0f * sc, pane_w - 132.0f * sc));
            const bool gpx_enter = ImGui::InputText(
                "##gnss_gpx_path", gpx_buf, sizeof(gpx_buf), ImGuiInputTextFlags_EnterReturnsTrue);
            const bool gpx_input_active = ImGui::IsItemActive();
            const bool gpx_blurred = ImGui::IsItemDeactivatedAfterEdit();
            if (gpx_enter || gpx_blurred || std::string_view(gpx_buf) != d.gnss_gpx_path) {
                d.gnss_gpx_path = gpx_buf;
                d.dirty = true;
            }
            ImGui::SameLine(0.0f, 8.0f * sc);
            if (ImGui::Button("Browse...##gnss_browse", ImVec2(96.0f * sc, 26.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::BrowseGpxFile;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
            }

            if (gnss_gpx_checked_path_ != d.gnss_gpx_path) {
                if (gpx_input_active && !gpx_enter) {
                    // Avoid synchronous disk I/O on every keystroke while typing a path.
                    gnss_gpx_valid_ = false;
                    gnss_gpx_status_ = "Press Enter or finish editing to validate GPX route.";
                } else if (!gpx_input_active || gpx_enter || gpx_blurred) {
                    gnss_gpx_checked_path_ = d.gnss_gpx_path;
                    gnss_gpx_valid_ = false;
                    gnss_gpx_status_.clear();
                    if (!d.gnss_gpx_path.empty()) {
                        const std::filesystem::path p(
                            std::u8string_view(
                                reinterpret_cast<const char8_t*>(d.gnss_gpx_path.data()),
                                d.gnss_gpx_path.size()));
                        std::error_code ec;
                        const auto sz = std::filesystem::file_size(p, ec);
                        if (ec) {
                            gnss_gpx_status_ = "GPX file not found or unreadable.";
                        } else if (sz == 0ULL || sz > qiv::gnss::kMaxGpxBytes) {
                            gnss_gpx_status_ = "GPX file is empty or exceeds the 4 MiB limit.";
                        } else {
                            std::ifstream ifs(p, std::ios::binary);
                            std::string content(static_cast<size_t>(sz), '\0');
                            if (!ifs.is_open() || !ifs.read(content.data(), static_cast<std::streamsize>(sz))) {
                                gnss_gpx_status_ = "Unable to read GPX file.";
                            } else if (const auto parsed = qiv::gnss::parse_gpx_route(content); parsed.has_value()) {
                                gnss_gpx_valid_ = true;
                                gnss_gpx_status_ =
                                    "Valid GPX route (" + std::to_string(parsed->size()) + " waypoints).";
                            } else {
                                gnss_gpx_status_ = "Invalid GPX: " + parsed.error();
                            }
                        }
                    }
                }
            }
            if (!gnss_gpx_status_.empty()) {
                ImGui::TextColored(
                    gnss_gpx_valid_ ? ImVec4(0.10f, 0.62f, 0.28f, 1.0f)
                                    : ImVec4(0.84f, 0.18f, 0.18f, 1.0f),
                    "%s", gnss_gpx_status_.c_str());
            } else {
                ImGui::TextDisabled("Select a standard .gpx track/route file (<= 4 MiB) to simulate movement.");
            }

            double spd = std::isfinite(d.gnss_gpx_speed_mps)
                             ? std::clamp(d.gnss_gpx_speed_mps, 0.1, 300.0)
                             : 10.0;
            ImGui::SetNextItemWidth(140.0f * sc);
            if (ImGui::InputDouble("Playback Speed (m/s)##gnss_speed", &spd, 1.0, 5.0, "%.1f")) {
                d.gnss_gpx_speed_mps = std::clamp(spd, 0.1, 300.0);
                d.dirty = true;
            }
            if (ImGui::Checkbox("Loop route continuously##gnss_loop", &d.gnss_gpx_loop)) {
                d.dirty = true;
            }

            ImGui::Spacing();
            const bool gpx_not_ready = (d.gnss_mode == "gpx" && !gnss_gpx_valid_);
            ImGui::BeginDisabled(gpx_not_ready);
            if (primary_accent_button("Apply Location Live##gnss_apply", ImVec2(180.0f * sc, 30.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::SetGnssLocation;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                state.pending_ui_action.settings = d;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled(
                gpx_not_ready
                    ? "Select a valid .gpx file to apply GPX route mode."
                    : "Updates running instance immediately.");
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 9) {
        // Developer options (loopback-only ADB, read-only system disk indicator, Phase 7B.8 root slot)
        if (begin_setting_card("##DevAdbCard", sc)) {
            ImGui::TextUnformatted("ADB debug");
            ImGui::TextDisabled(
                "Loopback-only local bridge (127.0.0.1) with RSA key authorization. Network/LAN exposure (0.0.0.0) is never permitted.");
            ImGui::Spacing();
            int adb_mode_idx = d.adb_enabled ? 1 : 0;
            const char* kAdbModes[] = {
                "Disabled",
                "Enable local connection (127.0.0.1)",
            };
            ImGui::SetNextItemWidth(std::max(220.0f * sc, std::min(340.0f * sc, pane_w - 32.0f * sc)));
            if (ImGui::Combo("##dev_adb_mode", &adb_mode_idx, kAdbModes, 2)) {
                const bool want_enabled = (adb_mode_idx == 1);
                if (d.adb_enabled != want_enabled) {
                    d.adb_enabled = want_enabled;
                    d.dirty = true;
                }
            }
            if (d.adb_enabled) {
                const std::string endpoint = format_local_adb_endpoint(d.adb_port);
                ImGui::Spacing();
                ImGui::AlignTextToFramePadding();
                if (!endpoint.empty()) {
                    ImGui::Text("Local ADB address: %s", endpoint.c_str());
                    ImGui::SameLine(0.0f, 10.0f * sc);
                    if (ImGui::Button("Copy address##dev_copy_adb", ImVec2(118.0f * sc, 26.0f * sc))) {
                        ImGui::SetClipboardText(endpoint.c_str());
                    }
                } else {
                    ImGui::TextUnformatted("Local ADB address: Auto-assigned on boot (127.0.0.1)");
                }
            } else {
                ImGui::Spacing();
                if (d.adb_port != 0u) {
                    ImGui::TextDisabled(
                        "ADB bridge will not open any host TCP socket on next boot (port %u remains reserved for this instance).",
                        static_cast<unsigned>(d.adb_port));
                } else {
                    ImGui::TextDisabled("ADB bridge will not open any host TCP socket on next boot.");
                }
            }
            ImGui::TextDisabled("Applies on next boot / restart.");
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##DevDiskSharingCard", sc)) {
            ImGui::TextUnformatted("Disk sharing");
            ImGui::Spacing();
            ImGui::BeginDisabled(true);
            int disk_mode_idx = 0;
            const char* kDiskModes[] = {
                "Read-only shared system disk (recommended)",
            };
            ImGui::SetNextItemWidth(std::max(240.0f * sc, std::min(360.0f * sc, pane_w - 32.0f * sc)));
            (void)ImGui::Combo("##dev_disk_sharing", &disk_mode_idx, kDiskModes, 1);
            ImGui::EndDisabled();
            ImGui::TextWrapped(
                "system.erofs.img and vendor.erofs.img are mounted immutable (read-only) and safely shared across instances; "
                "each instance owns an isolated sparse userdata.ext4.img.");
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##DevRootAccessCard", sc)) {
            const HudRootUiState& r = state.root_ui;
            ImGui::TextUnformatted("Root access (Developer opt-in)");
            ImGui::TextDisabled(
                "Optional, isolated, reversible developer environment. Stock stays unrooted, clean, and default.");
            ImGui::Spacing();

            auto phase_color = [&]() -> ImVec4 {
                switch (r.phase) {
                    case qiv::app::RootPhase::Active:
                        return ImVec4(0.10f, 0.62f, 0.28f, 1.0f);
                    case qiv::app::RootPhase::Degraded:
                        return ImVec4(0.84f, 0.52f, 0.08f, 1.0f);
                    case qiv::app::RootPhase::RecoveryRequired:
                        return ImVec4(0.84f, 0.18f, 0.18f, 1.0f);
                    case qiv::app::RootPhase::Preparing:
                    case qiv::app::RootPhase::Booting:
                    case qiv::app::RootPhase::Verifying:
                    case qiv::app::RootPhase::Restoring:
                        return ImVec4(0.08f, 0.45f, 0.82f, 1.0f);
                    case qiv::app::RootPhase::Off:
                        return ImVec4(0.45f, 0.48f, 0.54f, 1.0f);
                }
                return ImVec4(0.45f, 0.48f, 0.54f, 1.0f);
            };

            if (ImGui::BeginTable("##RootStatusTable", 2, ImGuiTableFlags_SizingFixedFit)) {
                auto status_row = [](const char* label, const char* value, const ImVec4* col = nullptr) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", label);
                    ImGui::TableNextColumn();
                    if (col != nullptr) {
                        ImGui::TextColored(*col, "%s", value);
                    } else {
                        ImGui::TextUnformatted(value);
                    }
                };
                status_row("Running environment", root_running_mode_label(r.running_mode));
                status_row("Selected for next boot", root_selected_mode_label(r.selected_mode));
                if (r.requested_mode.has_value()) {
                    const ImVec4 pending_col(0.08f, 0.45f, 0.82f, 1.0f);
                    status_row("Pending change", root_selected_mode_label(*r.requested_mode), &pending_col);
                }
                const ImVec4 pcol = phase_color();
                status_row("Phase", root_phase_label(r.phase), &pcol);

                const bool rt_warn = r.runtime_stale ||
                                     r.runtime_state == qiv::app::RootRuntimeState::Absent ||
                                     r.runtime_state == qiv::app::RootRuntimeState::Incompatible;
                const ImVec4 rt_col = (r.runtime_state == qiv::app::RootRuntimeState::Responding && !r.runtime_stale)
                                          ? ImVec4(0.10f, 0.62f, 0.28f, 1.0f)
                                          : (rt_warn ? ImVec4(0.84f, 0.52f, 0.08f, 1.0f)
                                                     : ImVec4(0.45f, 0.48f, 0.54f, 1.0f));
                status_row("Runtime", root_runtime_evidence_label(r.runtime_state, r.runtime_stale), &rt_col);

                const bool mgr_warn = r.manager_stale ||
                                      r.manager_state == qiv::app::RootManagerState::Absent ||
                                      r.manager_state == qiv::app::RootManagerState::Incompatible;
                const ImVec4 mgr_col = (r.manager_state == qiv::app::RootManagerState::Verified && !r.manager_stale)
                                           ? ImVec4(0.10f, 0.62f, 0.28f, 1.0f)
                                           : (mgr_warn ? ImVec4(0.84f, 0.52f, 0.08f, 1.0f)
                                                       : ImVec4(0.45f, 0.48f, 0.54f, 1.0f));
                status_row("Manager", root_manager_evidence_label(r.manager_state, r.manager_stale), &mgr_col);
                ImGui::EndTable();
            }

            if (!r.magisk_version.empty() || !r.build_id.empty()) {
                ImGui::Spacing();
                ImGui::TextDisabled(
                    "Approved tuple: %s%s%s",
                    r.build_id.empty() ? "unavailable" : r.build_id.c_str(),
                    r.magisk_version.empty() ? "" : " | Magisk ",
                    r.magisk_version.empty() ? "" : r.magisk_version.c_str());
            }

            if (!r.supported_launch) {
                ImGui::Spacing();
                ImGui::TextColored(
                    ImVec4(0.84f, 0.52f, 0.08f, 1.0f),
                    "Developer root activation is disabled for headless or raw CLI override launches.");
            } else if (!r.tuple_supported) {
                ImGui::Spacing();
                ImGui::TextColored(
                    ImVec4(0.84f, 0.52f, 0.08f, 1.0f),
                    "This Android image set does not match an approved developer root tuple.");
            }

            if (r.error_code != qiv::app::RootErrorCode::None ||
                r.phase == qiv::app::RootPhase::Degraded ||
                r.phase == qiv::app::RootPhase::RecoveryRequired) {
                ImGui::Spacing();
                const bool severe = r.phase == qiv::app::RootPhase::RecoveryRequired ||
                                    r.error_code == qiv::app::RootErrorCode::StockMissing ||
                                    r.error_code == qiv::app::RootErrorCode::AmbiguousPair ||
                                    r.error_code == qiv::app::RootErrorCode::Incompatible;
                const ImVec4 banner_col = severe
                                              ? ImVec4(0.84f, 0.18f, 0.18f, 1.0f)
                                              : ImVec4(0.84f, 0.52f, 0.08f, 1.0f);
                const char* guide = root_error_guidance_text(r.error_code);
                if (guide[0] != '\0') {
                    ImGui::TextColored(banner_col, "%s", guide);
                } else if (r.phase == qiv::app::RootPhase::Degraded) {
                    ImGui::TextColored(
                        banner_col,
                        "Developer mode is degraded. Your developer workspace is preserved; repair or switch to Stock without wiping user writes.");
                }
                if (!r.status_detail.empty() && r.status_detail != guide) {
                    ImGui::TextWrapped("%s", r.status_detail.c_str());
                }
            } else if (!r.in_progress && !r.status_detail.empty()) {
                ImGui::Spacing();
                ImGui::TextDisabled("%s", r.status_detail.c_str());
            }

            if (r.in_progress) {
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                static constexpr std::array<qiv::app::RootProgressStage, 5> kSteps = {
                    qiv::app::RootProgressStage::CheckingCompatibility,
                    qiv::app::RootProgressStage::VerifyingDownload,
                    qiv::app::RootProgressStage::PreparingWorkspace,
                    qiv::app::RootProgressStage::StartingAndroid,
                    qiv::app::RootProgressStage::CheckingRuntime,
                };
                if (r.progress_stage == qiv::app::RootProgressStage::ReturningToStock ||
                    r.progress_stage == qiv::app::RootProgressStage::RemovingWorkspace) {
                    ImGui::TextColored(
                        ImVec4(0.08f, 0.45f, 0.82f, 1.0f),
                        "Stage: %s",
                        root_progress_stage_label(r.progress_stage));
                } else {
                    int active_step = -1;
                    for (size_t i = 0u; i < kSteps.size(); ++i) {
                        if (kSteps[i] == r.progress_stage) {
                            active_step = static_cast<int>(i);
                            break;
                        }
                    }
                    for (size_t i = 0u; i < kSteps.size(); ++i) {
                        if (i > 0u) {
                            ImGui::SameLine(0.0f, 6.0f * sc);
                            ImGui::TextDisabled(">");
                            ImGui::SameLine(0.0f, 6.0f * sc);
                        }
                        const bool is_cur = (static_cast<int>(i) == active_step);
                        const bool is_done = (active_step >= 0 && static_cast<int>(i) < active_step);
                        if (is_cur) {
                            ImGui::TextColored(ImVec4(0.08f, 0.45f, 0.82f, 1.0f), "%s",
                                               root_progress_stage_label(kSteps[i]));
                        } else if (is_done) {
                            ImGui::TextColored(ImVec4(0.10f, 0.62f, 0.28f, 1.0f), "%s",
                                               root_progress_stage_label(kSteps[i]));
                        } else {
                            ImGui::TextDisabled("%s", root_progress_stage_label(kSteps[i]));
                        }
                    }
                }
                if (r.bytes_total > 0u) {
                    const float frac = std::clamp(
                        static_cast<float>(r.bytes_done) / static_cast<float>(r.bytes_total),
                        0.0f, 1.0f);
                    char ov[96]{};
                    std::snprintf(
                        ov, sizeof(ov), "%.2f / %.2f MiB",
                        bytes_to_mib(r.bytes_done), bytes_to_mib(r.bytes_total));
                    ImGui::ProgressBar(frac, ImVec2(-1.0f, 20.0f * sc), ov);
                }
                if (!r.status_detail.empty()) {
                    ImGui::TextWrapped("%s", r.status_detail.c_str());
                }
                ImGui::Spacing();
                if (ImGui::Button("Cancel##root_cancel", ImVec2(110.0f * sc, 28.0f * sc))) {
                    state.pending_ui_action.kind = HudUiActionKind::CancelRootOperation;
                    state.pending_ui_action.target_instance_id =
                        d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                }
            } else {
                ImGui::Spacing();
                const char* install_lbl = (r.retryable && r.error_code != qiv::app::RootErrorCode::None)
                                              ? "Retry Magisk setup & restart##root_enable"
                                              : "Install Magisk & restart##root_enable";
                ImGui::BeginDisabled(!can_trigger_enable_root(r));
                if (primary_accent_button(install_lbl, ImVec2(210.0f * sc, 30.0f * sc))) {
                    open_root_confirm_popup_ = true;
                    root_confirm_checked_ = false;
                    root_confirm_instance_uuid_ = r.instance_uuid;
                }
                ImGui::EndDisabled();

                if (r.running_mode == qiv::app::RootRunningMode::Developer ||
                    r.selected_mode == qiv::app::RootMode::Developer) {
                    ImGui::SameLine(0.0f, 8.0f * sc);
                    if (ImGui::Button("Return to stock & restart##root_stock_restart",
                                      ImVec2(205.0f * sc, 30.0f * sc))) {
                        state.pending_ui_action.kind = HudUiActionKind::ReturnToStockAndRestart;
                        state.pending_ui_action.target_instance_id =
                            d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                    }
                }

                if (can_trigger_boot_stock_offline(r)) {
                    ImGui::Spacing();
                    if (ImGui::Button("Boot stock now (offline)##root_boot_stock",
                                      ImVec2(200.0f * sc, 28.0f * sc))) {
                        state.pending_ui_action.kind = HudUiActionKind::BootStockNowOffline;
                        state.pending_ui_action.target_instance_id =
                            d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                    }
                    ImGui::SameLine(0.0f, 8.0f * sc);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("Works offline without .developer/, ADB, or network.");
                }

                ImGui::Spacing();
                ImGui::BeginDisabled(!can_trigger_remove_dev_workspace(r));
                if (ImGui::Button("Remove developer workspace##root_remove_ws",
                                  ImVec2(215.0f * sc, 28.0f * sc))) {
                    open_root_remove_popup_ = true;
                    root_remove_checked_ = false;
                    root_remove_instance_uuid_ = r.instance_uuid;
                }
                ImGui::EndDisabled();
                if (!can_trigger_remove_dev_workspace(r) && r.has_developer_workspace) {
                    ImGui::SameLine(0.0f, 8.0f * sc);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("Stop this instance before removing its developer workspace.");
                }

                ImGui::SameLine(0.0f, 8.0f * sc);
                if (ImGui::Button("Export diagnostic report##root_export_diag",
                                  ImVec2(190.0f * sc, 28.0f * sc))) {
                    state.pending_ui_action.kind = HudUiActionKind::ExportRootDiagnostic;
                    state.pending_ui_action.target_instance_id =
                        d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                }
            }
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();

    // Footer bar (responsive button cluster preventing overlap on narrow widths).
    ImGui::Separator();
    const float btn_close_w = 82.0f * sc;
    const float btn_save_w = 88.0f * sc;
    const float btn_action_w = 136.0f * sc;
    const float cluster_w = btn_close_w + btn_save_w + btn_action_w + 32.0f * sc;
    if (cur_modal_w >= cluster_w + 280.0f * sc) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(
            state.target_instance_running
                ? "Audio, camera, location, name & shell changes apply live; hardware changes apply on restart."
                : "Instance is stopped. Save or Save & Start to boot with new settings.");
        ImGui::SameLine(std::max(10.0f * sc, cur_modal_w - cluster_w));
    } else {
        ImGui::SetCursorPosX(std::max(10.0f * sc, cur_modal_w - cluster_w));
    }
    auto commit_draft_dims = [&]() {
        d.width = clamp_even_resolution(res_w_edit_);
        d.height = clamp_even_resolution(res_h_edit_);
        if (d.auto_dpi) {
            d.dpi = compute_recommended_android_dpi(d.width, d.height);
        }
    };
    if (ImGui::Button("Close", ImVec2(btn_close_w, 30.0f * sc))) {
        state.pending_ui_action.kind = HudUiActionKind::CloseSettingsWindow;
    }
    ImGui::SameLine();
    if (ImGui::Button("Save", ImVec2(btn_save_w, 30.0f * sc))) {
        commit_draft_dims();
        state.pending_ui_action.kind = HudUiActionKind::SaveSettings;
        state.pending_ui_action.target_instance_id =
            d.instance_id.empty() ? state.active_instance_id : d.instance_id;
        state.pending_ui_action.settings = d;
    }
    ImGui::SameLine();
    const char* primary_lbl = state.target_instance_running ? "Save & Restart" : "Save & Start";
    if (primary_accent_button(primary_lbl, ImVec2(btn_action_w, 30.0f * sc))) {
        commit_draft_dims();
        state.pending_ui_action.kind = state.target_instance_running
                                           ? HudUiActionKind::SaveSettingsAndRestart
                                           : HudUiActionKind::SaveSettingsAndStart;
        state.pending_ui_action.target_instance_id =
            d.instance_id.empty() ? state.active_instance_id : d.instance_id;
        state.pending_ui_action.settings = d;
    }

    ImGui::End();
    ImGui::PopStyleVar(2);
}

void ImGuiOverlay::render_gms_modal(HudState& state) {
    if (state.show_gms_disable_confirm) {
        ImGui::OpenPopup("Disable Google Play Store?##QivGmsDisable");
        state.show_gms_disable_confirm = false;
    }
    if (ImGui::BeginPopupModal("Disable Google Play Store?##QivGmsDisable", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("This instance has already booted with Google Play Store.");
        ImGui::TextWrapped(
            "Detaching Play Store from an existing userdata partition can cause package "
            "database errors. Choose 'Wipe Data & Disable' to reset this instance cleanly, "
            "or create a separate GMS-free instance instead.");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.82f, 0.16f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.12f, 0.12f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("Wipe Data & Disable", ImVec2(170.0f, 30.0f))) {
            const std::string target_id =
                !state.gms.target_instance_id.empty()
                    ? state.gms.target_instance_id
                    : (!state.settings_draft.instance_id.empty()
                           ? state.settings_draft.instance_id
                           : state.active_instance_id);
            state.pending_ui_action.kind = HudUiActionKind::DisableGms;
            state.pending_ui_action.target_instance_id = target_id;
            state.pending_ui_action.wipe_userdata = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(96.0f, 30.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (!state.show_gms_modal) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const auto [gw, gh] = compute_modal_bounds(vp->WorkSize.x, vp->WorkSize.y, 600.0f, 470.0f, sc);
    ImGui::SetNextWindowPos(
        ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
        ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(gw, gh), ImGuiCond_Appearing);

    if (!ImGui::Begin("Google Play Integration \xE2\x80\x94 Experimental##QivGmsModal", &state.show_gms_modal,
                      ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    const float footer_h = 46.0f * sc;
    ImGui::BeginChild("##GmsBodyScroll", ImVec2(0.0f, -footer_h), ImGuiChildFlags_None);
    if (fonts_.title != nullptr) {
        ImGui::PushFont(fonts_.title);
    }
    ImGui::TextWrapped("Google Play Integration \xE2\x80\x94 Experimental");
    if (fonts_.title != nullptr) {
        ImGui::PopFont();
    }
    ImGui::Spacing();

    static constexpr const char* kPlayFlowDisclaimerText =
        "QivPlayer is an independent Android emulator and is not Google Play Protect certified. "
        "Its base AOSP system image does not include proprietary Google applications or services.\n\n"
        "Google Play components are subject to separate licensing requirements. "
        "Where permitted, users may obtain or import compatible components for authorized use.\n\n"
        "Google Play, account sign-in, application compatibility and device integrity verification "
        "are not guaranteed. QivPlayer does not bypass Google's certification or security requirements.";

    ImGui::BeginChild("##GmsDisclaimerBox", ImVec2(-1.0f, 168.0f * sc), ImGuiChildFlags_Border);
    ImGui::TextWrapped("%s", kPlayFlowDisclaimerText);
    ImGui::EndChild();
    ImGui::Spacing();

    if constexpr (!qiv::app::kExperimentalPlayFlowEnabled) {
        ImGui::TextColored(
            ImVec4(0.84f, 0.18f, 0.18f, 1.0f),
            "Experimental Google Play integration is disabled in public production builds pending licensing review.");
        ImGui::Spacing();
    }

    ImGui::BeginDisabled(!qiv::app::kExperimentalPlayFlowEnabled);
    ImGui::Checkbox(
        "I have reviewed the applicable Google terms and confirm that my intended use is authorized.",
        &state.gms.disclaimer_accepted);
    ImGui::Spacing();

    int src_mode = state.gms.use_local_zip ? 1 : 0;
    ImGui::RadioButton("Official Google Android 16 Play Store SDK (dl.google.com)", &src_mode, 0);
    ImGui::RadioButton("Local GApps / System Image ZIP...", &src_mode, 1);
    state.gms.use_local_zip = (src_mode == 1);

    if (state.gms.use_local_zip) {
        ImGui::SameLine();
        if (ImGui::Button("Browse...")) {
            state.pending_ui_action.kind = HudUiActionKind::BrowseLocalGmsZip;
        }
        if (!state.gms.local_zip_path.empty()) {
            ImGui::TextWrapped("Selected: %s", state.gms.local_zip_path.c_str());
        }
    }
    ImGui::EndDisabled();

    ImGui::Spacing();
    if (state.gms.installing) {
        ImGui::ProgressBar(state.gms.progress, ImVec2(-1.0f, 22.0f * sc));
        ImGui::TextWrapped("%s", state.gms.stage_text.c_str());
    } else if (!state.gms.error_text.empty()) {
        ImGui::TextColored(ImVec4(0.84f, 0.18f, 0.18f, 1.0f), "Error: %s",
                           state.gms.error_text.c_str());
    } else if (state.gms.restart_recommended) {
        ImGui::TextColored(ImVec4(0.11f, 0.56f, 0.30f, 1.0f),
                           "Google Play Store overlay is ready! Restart device to activate.");
    } else if (state.gms.overlay_present && state.gms.enabled_for_instance) {
        ImGui::TextColored(ImVec4(0.11f, 0.56f, 0.30f, 1.0f),
                           "Google Play Store overlay is installed and enabled for this instance.");
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (state.gms.installing) {
        if (ImGui::Button("Cancel Download", ImVec2(140.0f * sc, 30.0f * sc))) {
            state.pending_ui_action.kind = HudUiActionKind::CancelGmsInstall;
        }
    } else {
        const bool can_start = qiv::app::kExperimentalPlayFlowEnabled &&
                               state.gms.disclaimer_accepted &&
                               (!state.gms.use_local_zip || !state.gms.local_zip_path.empty());
        ImGui::BeginDisabled(!can_start);
        const char* btn_label = state.gms.overlay_present
                                    ? "Enable / Reinstall Play Store"
                                    : "Accept & Install Play Store";
        const float main_btn_w = std::min(220.0f * sc, std::max(160.0f * sc, ImGui::GetWindowWidth() - 140.0f * sc));
        if (primary_accent_button(btn_label, ImVec2(main_btn_w, 30.0f * sc))) {
            state.pending_ui_action.kind = HudUiActionKind::StartGmsInstall;
            state.pending_ui_action.target_instance_id =
                !state.gms.target_instance_id.empty()
                    ? state.gms.target_instance_id
                    : state.active_instance_id;
            state.pending_ui_action.use_local_gms_zip = state.gms.use_local_zip;
            state.pending_ui_action.local_gms_zip_path = state.gms.local_zip_path;
        }
        ImGui::EndDisabled();

        if (state.gms.restart_recommended) {
            ImGui::SameLine();
            if (ImGui::Button("Restart Now", ImVec2(110.0f * sc, 30.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::RestartDevice;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
                state.show_gms_modal = false;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(80.0f * sc, 30.0f * sc))) {
            state.show_gms_modal = false;
        }
    }

    ImGui::End();
}

void ImGuiOverlay::render_boot_splash(HudState& state) {
    const bool show_idle_card = !state.boot.active && !state.has_vm_session && !state.manager_mode && state.toolbar_visible;
    if (!state.boot.active && !show_idle_card) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const float bar_h = static_cast<float>(effective_top_bar_height(state));
    const float dock_w = static_cast<float>(effective_right_dock_width(state));
    const ImVec2 area_pos(vp->WorkPos.x, vp->WorkPos.y + bar_h);
    const ImVec2 area_size(std::max(1.0f, vp->WorkSize.x - dock_w), std::max(1.0f, vp->WorkSize.y - bar_h));

    // Full-viewport backdrop behind the centered Fluent loading / idle card.
    ImGui::SetNextWindowPos(area_pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(area_size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const ImVec4 backdrop_col = state.dark_theme
                                    ? ImVec4(0.07f, 0.09f, 0.13f, 0.96f)
                                    : ImVec4(0.95f, 0.96f, 0.98f, 0.96f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, backdrop_col);
    constexpr ImGuiWindowFlags kSplashFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (ImGui::Begin("##QivBootSplashRoot", nullptr, kSplashFlags)) {
        const float card_w = std::min(460.0f * sc, std::max(280.0f * sc, area_size.x - 48.0f * sc));
        const float card_h = (state.boot.failed ? 250.0f : 210.0f) * sc;
        const ImVec2 card_pos(
            area_pos.x + (area_size.x - card_w) * 0.5f,
            area_pos.y + (area_size.y - card_h) * 0.5f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 card_bg = state.dark_theme
                                  ? IM_COL32(28, 33, 44, 250)
                                  : IM_COL32(255, 255, 255, 252);
        const ImU32 card_border = state.dark_theme
                                      ? IM_COL32(58, 68, 88, 220)
                                      : IM_COL32(220, 226, 236, 255);
        dl->AddRectFilled(
            ImVec2(card_pos.x, card_pos.y + 4.0f),
            ImVec2(card_pos.x + card_w, card_pos.y + card_h + 4.0f),
            IM_COL32(0, 0, 0, state.dark_theme ? 90 : 24),
            14.0f);
        dl->AddRectFilled(
            card_pos,
            ImVec2(card_pos.x + card_w, card_pos.y + card_h),
            card_bg,
            12.0f);
        dl->AddRect(
            card_pos,
            ImVec2(card_pos.x + card_w, card_pos.y + card_h),
            card_border,
            12.0f,
            0,
            1.0f);

        ImGui::SetCursorScreenPos(ImVec2(card_pos.x + 28.0f * sc, card_pos.y + 24.0f * sc));
        ImGui::BeginGroup();

        // Crisp accent emblem pill + title.
        const ImVec2 badge_min = ImGui::GetCursorScreenPos();
        const ImVec2 badge_max(badge_min.x + 42.0f * sc, badge_min.y + 42.0f * sc);
        dl->AddRectFilled(badge_min, badge_max, IM_COL32(0, 120, 212, 255), 10.0f);
        dl->AddText(
            ImVec2(badge_min.x + 9.0f * sc, badge_min.y + 13.0f * sc),
            IM_COL32(255, 255, 255, 255),
            "QIV");
        ImGui::Dummy(ImVec2(42.0f * sc, 42.0f * sc));
        ImGui::SameLine(0.0f, 14.0f * sc);
        ImGui::BeginGroup();
        if (fonts_.title != nullptr) {
            ImGui::PushFont(fonts_.title);
        }
        const std::string& title = state.boot.title.empty() ? state.active_instance_name : state.boot.title;
        ImGui::TextUnformatted(title.c_str());
        if (fonts_.title != nullptr) {
            ImGui::PopFont();
        }
        const ImVec4 muted = state.dark_theme
                                 ? ImVec4(0.68f, 0.73f, 0.82f, 1.0f)
                                 : ImVec4(0.38f, 0.43f, 0.50f, 1.0f);
        ImGui::TextColored(muted, "Android 16  |  %s", state.active_instance_name.c_str());
        ImGui::EndGroup();

        ImGui::Dummy(ImVec2(0.0f, 20.0f * sc));

        if (show_idle_card) {
            ImGui::PushTextWrapPos(card_pos.x + card_w - 28.0f * sc);
            ImGui::TextUnformatted("No Android device is running in this window.");
            ImGui::TextColored(muted, "Launch or manage Android 16 instances from Device Manager.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0.0f, 14.0f * sc));
            if (primary_accent_button("Open Device Manager", ImVec2(180.0f * sc, 32.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::OpenManagerWindow;
            }
            ImGui::SameLine(0.0f, 10.0f * sc);
            if (ImGui::Button("Close", ImVec2(92.0f * sc, 32.0f * sc))) {
                state.boot.request_close = true;
            }
        } else if (!state.boot.failed) {
            const float bar_w = std::max(120.0f * sc, card_w - 56.0f * sc);
            const float bar_height = 8.0f * sc;
            const ImVec2 track_min = ImGui::GetCursorScreenPos();
            const ImVec2 track_max(track_min.x + bar_w, track_min.y + bar_height);
            const ImU32 track_col = state.dark_theme
                                        ? IM_COL32(48, 56, 72, 255)
                                        : IM_COL32(230, 235, 242, 255);
            const ImU32 fill_col = state.dark_theme
                                       ? IM_COL32(96, 205, 255, 255)
                                       : IM_COL32(0, 120, 212, 255);
            dl->AddRectFilled(track_min, track_max, track_col, 4.0f * sc);

            const float clamped = std::clamp(state.boot.progress, 0.04f, 1.0f);
            const float fill_w = bar_w * clamped;
            dl->AddRectFilled(
                track_min,
                ImVec2(track_min.x + fill_w, track_max.y),
                fill_col,
                4.0f * sc);

            // Animated shimmer sweep so the splash visibly animates at 60 FPS during boot.
            if (clamped < 0.99f) {
                const float phase = static_cast<float>(std::fmod(state.now_s * 0.75, 1.35)) - 0.25f;
                const float shim_w = bar_w * 0.24f;
                const float s0 = std::clamp(track_min.x + phase * bar_w, track_min.x, track_max.x);
                const float s1 = std::clamp(s0 + shim_w, track_min.x, track_max.x);
                if (s1 > s0 + 2.0f) {
                    dl->AddRectFilled(
                        ImVec2(s0, track_min.y),
                        ImVec2(s1, track_max.y),
                        IM_COL32(255, 255, 255, state.dark_theme ? 95 : 135),
                        4.0f * sc);
                }
            }
            ImGui::Dummy(ImVec2(bar_w, bar_height + 10.0f * sc));

            const char* stage_txt = state.boot.stage_text.empty()
                                        ? "Starting Android 16..."
                                        : state.boot.stage_text.c_str();
            ImGui::TextUnformatted(stage_txt);
            ImGui::TextColored(muted, "Progress: %.0f%% - Window remains responsive while booting.",
                               static_cast<double>(clamped * 100.0f));
        } else {
            ImGui::PushTextWrapPos(card_pos.x + card_w - 28.0f * sc);
            ImGui::TextColored(
                ImVec4(0.84f, 0.19f, 0.19f, 1.0f),
                "Startup Failed: %s",
                state.boot.error_text.empty() ? "Unknown initialization error" : state.boot.error_text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0.0f, 16.0f * sc));
            if (ImGui::Button("Open Device Manager", ImVec2(172.0f * sc, 32.0f * sc))) {
                state.pending_ui_action.kind = HudUiActionKind::OpenManagerWindow;
            }
            ImGui::SameLine(0.0f, 10.0f * sc);
            if (ImGui::Button("Close", ImVec2(92.0f * sc, 32.0f * sc))) {
                state.boot.request_close = true;
            }
        }

        ImGui::EndGroup();
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

void ImGuiOverlay::render_toast(const HudState& state) {
    if (state.toast_message.empty() || state.now_s > state.toast_expires_at_s) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const float w = std::min(520.0f * sc, std::max(240.0f, vp->WorkSize.x - 40.0f * sc));
    ImGui::SetNextWindowPos(
        ImVec2(vp->WorkPos.x + (vp->WorkSize.x - w) * 0.5f,
               vp->WorkPos.y + vp->WorkSize.y - 54.0f * sc),
        ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.92f);
    constexpr ImGuiWindowFlags kToastFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##QivToast", nullptr, kToastFlags)) {
        ImGui::TextUnformatted(state.toast_message.c_str());
    }
    ImGui::End();
}

void ImGuiOverlay::render_fps_counter_pill(const HudState& state) {
    if (!state.show_fps_overlay || state.boot.active || state.manager_mode ||
        state.settings_mode || state.location_picker_mode) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float sc = dpi_scale_;
    const float top_off = static_cast<float>(effective_top_bar_height(state)) + 8.0f * sc;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + 10.0f * sc, vp->WorkPos.y + top_off), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.72f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * sc);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * sc, 4.0f * sc));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(0.0f, 0.0f));
    constexpr ImGuiWindowFlags kFpsFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##QivFpsBadge", nullptr, kFpsFlags)) {
        const double shown_fps = (state.fps > 0.0) ? state.fps : 0.0;
        if (state.idle_fps_throttled) {
            ImGui::Text("%.0f FPS (Idle)", shown_fps);
        } else {
            ImGui::Text("%.0f FPS", shown_fps);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

void ImGuiOverlay::render(
    HudState& state,
    MapPickerView* map_picker,
    MapPickerUiActions* map_actions) {
    if (!initialized_) {
        return;
    }

    if (state.dark_theme != applied_dark_theme_) {
        apply_fluent_theme(state.dark_theme, dpi_scale_);
        applied_dark_theme_ = state.dark_theme;
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    if (state.manager_mode) {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(vp->WorkSize, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 16.0f));
        constexpr ImGuiWindowFlags kMgrFlags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus;
        if (ImGui::Begin("##QivDeviceManagerRoot", nullptr, kMgrFlags)) {
            if (fonts_.title != nullptr) {
                ImGui::PushFont(fonts_.title);
            }
            ImGui::TextUnformatted("QivPlayer - Multi-Device Manager");
            if (fonts_.title != nullptr) {
                ImGui::PopFont();
            }
            ImGui::Spacing();
            render_device_manager_content(state, true);
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    } else if (state.settings_mode) {
        render_settings_view(state);
    } else if (state.location_picker_mode && map_picker != nullptr) {
        const auto m_acts = map_picker->render_fullscreen(dpi_scale_, state.dark_theme);
        if (map_actions != nullptr) {
            *map_actions = m_acts;
        }
    } else {
        render_top_control_bar(state);
        render_right_quick_dock(state);
        render_boot_splash(state);

        if (keymap_editor_.is_open()) {
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            const uint32_t bar_h = effective_top_bar_height(state);
            const uint32_t dock_w = effective_right_dock_width(state);
            const auto guest_vp = compute_guest_viewport(
                static_cast<uint32_t>(std::max(0.0f, vp->WorkSize.x)),
                static_cast<uint32_t>(std::max(0.0f, vp->WorkSize.y)),
                bar_h,
                dock_w);
            const auto [gw, gh] = resolve_keymap_guest_dimensions(
                state.gfx.frame_width,
                state.gfx.frame_height,
                state.gfx.configured_width,
                state.gfx.configured_height);
            const auto kres = keymap_editor_.render(guest_vp, gw, gh, fonts_, state.dark_theme, dpi_scale_);
            if (kres.request_save) {
                state.pending_ui_action.kind = HudUiActionKind::SaveKeymapProfile;
                state.pending_ui_action.keymap_profile_name = kres.profile_name;
                state.pending_ui_action.keymap_profile = kres.profile;
            } else if (kres.request_load) {
                state.pending_ui_action.kind = HudUiActionKind::LoadKeymapProfile;
                state.pending_ui_action.keymap_profile_name = kres.profile_name;
            } else if (kres.apply_live) {
                state.pending_ui_action.kind = HudUiActionKind::ApplyKeymapLive;
                state.pending_ui_action.keymap_profile = kres.profile;
            }
        }

        render_fps_counter_pill(state);
        render_telemetry_hud(state);
    }

    render_gms_modal(state);
    render_root_modals(state);
    render_toast(state);

    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    thumbnail_cache_.flush_deferred();
    if (map_picker != nullptr) {
        map_picker->flush_deferred();
    }
}

void ImGuiOverlay::shutdown() noexcept {
    if (!initialized_) {
        return;
    }
    keymap_editor_.close();
    thumbnail_cache_.clear();
    device_ = nullptr;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    initialized_ = false;
    fonts_ = {};
}

std::span<const DisplayPreset> display_presets() noexcept {
    static constexpr std::array<DisplayPreset, 17> kDisplayPresets = {{
        // Tablet (Landscape) — up to 4K UHD in standard Play Store DPI buckets {320, 420, 480}
        {DisplayCategory::Tablet,    "3840 x 2160, 480 DPI (4K UHD Tablet)",   3840u, 2160u, 480u},
        {DisplayCategory::Tablet,    "2560 x 1440, 420 DPI (QHD Tablet)",      2560u, 1440u, 420u},
        {DisplayCategory::Tablet,    "1920 x 1080, 320 DPI (FHD Tablet)",      1920u, 1080u, 320u},
        {DisplayCategory::Tablet,    "1600 x 900, 320 DPI (HD+ Tablet)",       1600u,  900u, 320u},
        {DisplayCategory::Tablet,    "1280 x 720, 320 DPI (HD Tablet)",        1280u,  720u, 320u},
        // Phone (Portrait) — 4K UHD + modern 20:9 + classic 16:9 in {320, 420, 480, 640} DPI
        {DisplayCategory::Phone,     "2160 x 3840, 640 DPI (4K UHD Phone)",    2160u, 3840u, 640u},
        {DisplayCategory::Phone,     "1440 x 3200, 480 DPI (QHD+ 20:9 Phone)", 1440u, 3200u, 480u},
        {DisplayCategory::Phone,     "1440 x 2560, 480 DPI (QHD 16:9 Phone)",  1440u, 2560u, 480u},
        {DisplayCategory::Phone,     "1080 x 2400, 420 DPI (FHD+ 20:9 Phone)", 1080u, 2400u, 420u},
        {DisplayCategory::Phone,     "1080 x 1920, 420 DPI (FHD 16:9 Phone)",  1080u, 1920u, 420u},
        {DisplayCategory::Phone,     "900 x 1600, 320 DPI (HD+ 16:9 Phone)",    900u, 1600u, 320u},
        {DisplayCategory::Phone,     "720 x 1600, 320 DPI (HD+ 20:9 Phone)",    720u, 1600u, 320u},
        {DisplayCategory::Phone,     "720 x 1280, 320 DPI (HD 16:9 Phone)",     720u, 1280u, 320u},
        // UltraWide — standard {320, 420} DPI
        {DisplayCategory::UltraWide, "3440 x 1440, 420 DPI (UWQHD UltraWide)", 3440u, 1440u, 420u},
        {DisplayCategory::UltraWide, "2560 x 1080, 320 DPI (UWFHD UltraWide)", 2560u, 1080u, 320u},
        {DisplayCategory::UltraWide, "1920 x 864, 320 DPI (20:9 UltraWide)",   1920u,  864u, 320u},
        {DisplayCategory::UltraWide, "1680 x 720, 320 DPI (21:9 UltraWide)",   1680u,  720u, 320u},
    }};
    return kDisplayPresets;
}

std::span<const PerformancePreset> performance_presets() noexcept {
    static constexpr std::array<PerformancePreset, 6> kPerfPresets = {{
        {"Minimal (1 Core / 1 GB RAM / 64 GB Storage)",   "low",     1u,  1024u,  64u},
        {"Light (2 Cores / 2 GB RAM / 64 GB Storage)",    "low",     2u,  2048u,  64u},
        {"Balanced (4 Cores / 4 GB RAM / 64 GB Storage)", "desktop", 4u,  4096u,  64u},
        {"Smooth (4 Cores / 6 GB RAM / 128 GB Storage)",  "desktop", 4u,  6144u, 128u},
        {"High (6 Cores / 8 GB RAM / 128 GB Storage)",    "desktop", 6u,  8192u, 128u},
        {"Ultra (8 Cores / 12 GB RAM / 256 GB Storage)",  "desktop", 8u, 12288u, 256u},
    }};
    return kPerfPresets;
}

std::span<const GfxBackendOption> gfx_backend_options() noexcept {
    if constexpr (qiv::gfx::kDefaultAutoSelectsVulkan) {
        static constexpr std::array<GfxBackendOption, 4> kVulkanDefaultOptions = {{
            {"auto",     "Auto \xE2\x80\x94 Vulkan 1.3 + GLES 3.2 (Recommended)"},
            {"vulkan",   "Vulkan 1.3 + GLES 3.2"},
            {"angle",    "DirectX 11 (ANGLE ES 3.0)"},
            {"software", "Software (WARP)"},
        }};
        return kVulkanDefaultOptions;
    } else {
        static constexpr std::array<GfxBackendOption, 4> kAngleDefaultOptions = {{
            {"auto",     "Auto \xE2\x80\x94 DirectX 11 (ANGLE)"},
            {"vulkan",   "Vulkan (Preview)"},
            {"angle",    "DirectX 11 (ANGLE)"},
            {"software", "Software (WARP)"},
        }};
        return kAngleDefaultOptions;
    }
}

int gfx_backend_option_index(std::string_view value) noexcept {
    const auto opts = gfx_backend_options();
    for (size_t i = 0u; i < opts.size(); ++i) {
        if (value == opts[i].value) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

const char* gfx_backend_value_for_index(int index) noexcept {
    const auto opts = gfx_backend_options();
    if (index < 0 || static_cast<size_t>(index) >= opts.size()) {
        return opts[0].value;
    }
    return opts[static_cast<size_t>(index)].value;
}

std::string format_hud_vulkan_telemetry_line(const HudGraphicsSummary& gfx) {
    if (!gfx.vulkan_active) {
        return {};
    }
    char buf[192]{};
    const char* vk_cache_label = gfx.vk_pipeline_cache_loaded ? "Warm" : "Cold";
    std::snprintf(buf, sizeof(buf),
                  "Vulkan 1.3 Active | Submits: %llu | Sessions: %u | VkCache: %s",
                  static_cast<unsigned long long>(gfx.vk_submissions),
                  gfx.vk_active_sessions,
                  vk_cache_label);
    return std::string(buf);
}

std::string format_hud_shader_cache_line(const HudGraphicsSummary& gfx) {
    char buf[160]{};
    if (gfx.vulkan_active) {
        std::snprintf(buf, sizeof(buf),
                      "Shader Cache: %llu hits (%.2f MiB)",
                      static_cast<unsigned long long>(gfx.shader_cache_hits),
                      bytes_to_mib(gfx.shader_cache_bytes));
    } else {
        std::snprintf(buf, sizeof(buf),
                      "Shader Cache: %llu hits (%.2f MiB)   |   VkPipelineCache: Inactive",
                      static_cast<unsigned long long>(gfx.shader_cache_hits),
                      bytes_to_mib(gfx.shader_cache_bytes));
    }
    return std::string(buf);
}

AppTabBarLayout compute_app_tab_bar_layout(
    float available_width_px,
    size_t total_app_tabs,
    float dpi_scale) noexcept {
    AppTabBarLayout out{};
    if (total_app_tabs == 0u || available_width_px <= 0.0f) {
        return out;
    }
    const float sc = std::clamp(dpi_scale, 0.75f, 3.0f);
    const float min_tab_w = 82.0f * sc;
    const float max_tab_w = 148.0f * sc;
    const float gap = 4.0f * sc;
    const float ov_w = 44.0f * sc;

    const float all_min_w =
        static_cast<float>(total_app_tabs) * min_tab_w +
        static_cast<float>(total_app_tabs - 1u) * gap;
    if (all_min_w <= available_width_px) {
        out.visible_count = total_app_tabs;
        out.overflow_count = 0u;
        out.show_overflow_button = false;
        const float per = (available_width_px - static_cast<float>(total_app_tabs - 1u) * gap) /
                          static_cast<float>(total_app_tabs);
        out.tab_width = std::clamp(per, min_tab_w, max_tab_w);
        out.total_used_px = static_cast<float>(total_app_tabs) * out.tab_width +
                            static_cast<float>(total_app_tabs - 1u) * gap;
        return out;
    }

    out.show_overflow_button = true;
    const float budget_for_tabs = available_width_px - ov_w;
    size_t fit = 0u;
    if (budget_for_tabs >= min_tab_w + gap) {
        fit = static_cast<size_t>(budget_for_tabs / (min_tab_w + gap));
        if (fit >= total_app_tabs) {
            fit = total_app_tabs - 1u;
        }
    }
    out.visible_count = fit;
    out.overflow_count = total_app_tabs - fit;
    if (fit > 0u) {
        const float per = (budget_for_tabs - static_cast<float>(fit) * gap) / static_cast<float>(fit);
        out.tab_width = std::clamp(per, min_tab_w, max_tab_w);
        out.total_used_px = static_cast<float>(fit) * out.tab_width +
                            static_cast<float>(fit) * gap + ov_w;
    } else {
        out.tab_width = 0.0f;
        out.total_used_px = std::min(available_width_px, ov_w);
    }
    return out;
}

void populate_draft_from_card(HudSettingsDraft& draft, const HudInstanceCard& card) {
    populate_draft_from_card_impl(draft, card);
}

void apply_device_model_preset_to_draft(HudSettingsDraft& draft, std::string_view preset_id) {
    const auto* preset = qiv::app::find_device_model_preset(preset_id);
    if (preset == nullptr) {
        draft.model_preset_id = "custom";
        draft.identity_overrides_enabled =
            qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
        draft.dirty = true;
        return;
    }
    draft.model_preset_id = preset->id;
    if (preset->marketing_name != nullptr && preset->marketing_name[0] != '\0') {
        draft.display_name = preset->marketing_name;
    }
    draft.device_brand = preset->brand;
    draft.device_manufacturer = preset->manufacturer;
    draft.device_model = preset->model;
    draft.device_code = preset->device_code;
    draft.identity_overrides_enabled =
        qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
    draft.dirty = true;
}

void apply_recommended_tier_to_draft(
    HudSettingsDraft& draft,
    const qiv::app::RecommendedMemoryTier& tier,
    std::optional<HostResourceLimits> limits) {
    const uint32_t max_vcpus = limits.has_value() ? std::clamp(limits->max_vcpus, 1u, 8u) : 8u;
    const uint32_t max_ram = limits.has_value() ? std::clamp(limits->max_ram_mb, 1024u, 12288u) : 12288u;
    draft.vcpus = std::clamp(tier.vcpus, 1u, max_vcpus);
    draft.ram_mb = std::clamp(tier.ram_mb, 1024u, max_ram);
    draft.profile_name = (draft.ram_mb < 3072u) ? "low" : "desktop";
    const uint32_t floor_gb = std::max(4u, draft.min_storage_gb);
    draft.storage_gb = std::max(floor_gb, std::clamp(tier.storage_gb, 4u, 256u));
    draft.dirty = true;
}

void apply_gpu_preset_to_draft(HudSettingsDraft& draft, std::string_view gpu_preset_id) {
    // A catalog id brings the catalog's strings. "custom" keeps the draft's strings when they are
    // valid. Every other id moves through the migration map (Phase 6I, D21).
    qiv::app::GpuIdentity next = qiv::app::normalize_gpu_identity(
        qiv::app::GpuIdentity{std::string(gpu_preset_id), draft.gpu_vendor, draft.gpu_renderer});
    draft.gpu_preset_id = std::move(next.preset_id);
    draft.gpu_vendor = std::move(next.vendor);
    draft.gpu_renderer = std::move(next.renderer);
    draft.identity_overrides_enabled =
        qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
    draft.dirty = true;
}

bool apply_custom_gpu_to_draft(
    HudSettingsDraft& draft,
    std::string_view vendor,
    std::string_view renderer) {
    if (!qiv::app::is_valid_custom_gpu_identity(vendor, renderer)) {
        return false;
    }
    draft.gpu_preset_id = std::string(qiv::app::kCustomPresetId);
    draft.gpu_vendor = std::string(vendor);
    draft.gpu_renderer = std::string(renderer);
    draft.identity_overrides_enabled =
        qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
    draft.dirty = true;
    return true;
}

std::string generate_random_luhn_imei() noexcept {
    static constexpr const char* kTacPrefixes[] = {
        "35391809", "35693803", "35209900", "35847110", "35404911"
    };
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<size_t> tac_dist(0u, std::size(kTacPrefixes) - 1u);
    std::uniform_int_distribution<int> digit_dist(0, 9);

    std::string imei = kTacPrefixes[tac_dist(rng)];
    for (int i = 0; i < 6; ++i) {
        imei.push_back(static_cast<char>('0' + digit_dist(rng)));
    }
    int sum = 0;
    bool dbl = true;
    for (size_t i = imei.size(); i > 0u; --i) {
        int d = imei[i - 1u] - '0';
        if (dbl) {
            d *= 2;
            if (d > 9) {
                d -= 9;
            }
        }
        sum += d;
        dbl = !dbl;
    }
    imei.push_back(static_cast<char>('0' + ((10 - (sum % 10)) % 10)));
    return imei;
}

namespace {

bool contains_host_path_marker(std::string_view sv) noexcept {
    if (sv.find(":\\") != std::string_view::npos ||
        sv.find(":/") != std::string_view::npos ||
        sv.find("\\\\") != std::string_view::npos) {
        return true;
    }
    return contains_case_insensitive(sv, "%LOCALAPPDATA%") ||
           contains_case_insensitive(sv, "%USERPROFILE%");
}

std::string sanitize_summary_field(std::string_view sv, std::string_view fallback) {
    if (sv.empty()) {
        return std::string(fallback);
    }
    if (contains_host_path_marker(sv)) {
        return std::string(fallback);
    }
    std::string out;
    out.reserve(std::min<size_t>(sv.size(), 96u));
    for (size_t i = 0u; i < sv.size() && out.size() < 96u; ++i) {
        const unsigned char ch = static_cast<unsigned char>(sv[i]);
        if (ch >= 0x20u && ch != 0x7Fu) {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out.empty() ? std::string(fallback) : out;
}

std::string format_gib(uint64_t bytes) {
    const double gib = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "%.2f GiB", gib);
    return buf;
}

} // namespace

const char* root_running_mode_label(qiv::app::RootRunningMode m) noexcept {
    switch (m) {
        case qiv::app::RootRunningMode::Stock:     return "Stock";
        case qiv::app::RootRunningMode::Developer: return "Developer";
        case qiv::app::RootRunningMode::Stopped:   return "Stopped";
        case qiv::app::RootRunningMode::Unknown:   return "Status unknown";
    }
    return "Status unknown";
}

const char* root_selected_mode_label(qiv::app::RootMode m) noexcept {
    switch (m) {
        case qiv::app::RootMode::Stock:     return "Stock";
        case qiv::app::RootMode::Developer: return "Developer";
    }
    return "Stock";
}

const char* root_phase_label(qiv::app::RootPhase p) noexcept {
    switch (p) {
        case qiv::app::RootPhase::Off:              return "Off";
        case qiv::app::RootPhase::Preparing:        return "Preparing";
        case qiv::app::RootPhase::Booting:          return "Booting";
        case qiv::app::RootPhase::Verifying:        return "Verifying";
        case qiv::app::RootPhase::Active:           return "Active";
        case qiv::app::RootPhase::Degraded:         return "Degraded";
        case qiv::app::RootPhase::Restoring:        return "Restoring";
        case qiv::app::RootPhase::RecoveryRequired: return "Recovery required";
    }
    return "Off";
}

const char* root_runtime_evidence_label(
    qiv::app::RootRuntimeState state, bool stale) noexcept {
    if (stale) {
        return "Stale \xE2\x80\x94 rechecking";
    }
    switch (state) {
        case qiv::app::RootRuntimeState::Responding:   return "Responding";
        case qiv::app::RootRuntimeState::Absent:       return "Absent";
        case qiv::app::RootRuntimeState::Incompatible: return "Incompatible";
        case qiv::app::RootRuntimeState::Unknown:      return "Status unknown";
    }
    return "Status unknown";
}

const char* root_manager_evidence_label(
    qiv::app::RootManagerState state, bool stale) noexcept {
    if (stale) {
        return "Stale \xE2\x80\x94 rechecking";
    }
    switch (state) {
        case qiv::app::RootManagerState::Verified:     return "Verified";
        case qiv::app::RootManagerState::Absent:       return "Absent";
        case qiv::app::RootManagerState::Incompatible: return "Incompatible";
        case qiv::app::RootManagerState::Unknown:      return "Status unknown";
    }
    return "Status unknown";
}

const char* root_progress_stage_label(qiv::app::RootProgressStage s) noexcept {
    switch (s) {
        case qiv::app::RootProgressStage::Idle:                  return "Idle";
        case qiv::app::RootProgressStage::CheckingCompatibility: return "Checking compatibility";
        case qiv::app::RootProgressStage::VerifyingDownload:     return "Verifying download";
        case qiv::app::RootProgressStage::PreparingWorkspace:    return "Preparing workspace";
        case qiv::app::RootProgressStage::StartingAndroid:       return "Starting Android";
        case qiv::app::RootProgressStage::CheckingRuntime:       return "Checking runtime";
        case qiv::app::RootProgressStage::ReturningToStock:      return "Returning to stock";
        case qiv::app::RootProgressStage::RemovingWorkspace:     return "Removing workspace";
    }
    return "Idle";
}

const char* root_error_guidance_text(qiv::app::RootErrorCode code) noexcept {
    switch (code) {
        case qiv::app::RootErrorCode::None:
            return "";
        case qiv::app::RootErrorCode::RuntimeUnavailable:
            return "Root runtime did not respond. Retry activation or use Boot stock now (offline).";
        case qiv::app::RootErrorCode::ManagerUnavailable:
            return "Root manager app is missing or unverified. Reinstall the approved manager inside Developer mode or boot Stock offline.";
        case qiv::app::RootErrorCode::Incompatible:
            return "Installed images do not match the approved developer tuple. Boot Stock offline or update to a matching build.";
        case qiv::app::RootErrorCode::AmbiguousPair:
            return "Developer workspace metadata is inconsistent. Use Boot stock now (offline) to recover safely without wiping Stock.";
        case qiv::app::RootErrorCode::Busy:
            return "This instance is busy or still running. Wait for it to finish or stop it gracefully and retry.";
        case qiv::app::RootErrorCode::Timeout:
            return "Timed out waiting for the instance to stop or respond. Close it manually and retry.";
        case qiv::app::RootErrorCode::StockMissing:
            return "Stock instance disk is missing. QivPlayer did not recreate a replacement disk; restore your Stock files or create a new instance.";
    }
    return "Root operation failed. Use Boot stock now (offline) to return safely.";
}

std::string format_root_confirmation_summary(const HudRootUiState& s) {
    const std::string name = sanitize_summary_field(s.instance_display_name, "Android Device");
    const std::string uuid = sanitize_summary_field(s.instance_uuid, "unknown");
    const std::string build = sanitize_summary_field(s.build_id, "approved-tuple");
    const std::string magisk = sanitize_summary_field(s.magisk_version, "31.1");
    const std::string qivroot = sanitize_summary_field(s.qivroot_version, "");

    std::string out;
    out.reserve(640u);
    out.append("Target instance: ");
    out.append(name);
    out.append(" (UUID: ");
    out.append(uuid);
    out.append(")\nBuild tuple: ");
    out.append(build);
    out.append("\nRoot runtime: Magisk ");
    out.append(magisk);
    if (!qivroot.empty()) {
        out.append(" | QivRoot ");
        out.append(qivroot);
    }
    out.append("\nEstimated disk space (including recovery copies): ");
    out.append(format_gib(s.required_disk_bytes));
    out.append("\n\nThis creates a separate fresh developer workspace. ");
    out.append("Your Stock instance apps and data stay unrooted and untouched.\n");
    out.append("Magisk v31.1 uses pre-grant Superuser rules and requires one-time in-app setup ");
    out.append("after first Developer boot to finalize /data/adb/magisk.");
    return out;
}

bool can_trigger_enable_root(const HudRootUiState& s) noexcept {
    return s.supported_launch &&
           s.tuple_supported &&
           !s.in_progress &&
           s.error_code != qiv::app::RootErrorCode::StockMissing;
}

bool can_trigger_boot_stock_offline(const HudRootUiState& s) noexcept {
    return s.has_developer_workspace ||
           s.phase == qiv::app::RootPhase::RecoveryRequired ||
           s.phase == qiv::app::RootPhase::Degraded ||
           s.selected_mode == qiv::app::RootMode::Developer;
}

bool can_trigger_remove_dev_workspace(const HudRootUiState& s) noexcept {
    return s.can_remove_workspace &&
           s.has_developer_workspace &&
           !s.in_progress &&
           s.running_mode == qiv::app::RootRunningMode::Stopped;
}

void ImGuiOverlay::render_root_modals(HudState& state) {
    const HudRootUiState& r = state.root_ui;
    const float sc = dpi_scale_;

    if (open_root_confirm_popup_) {
        root_confirm_checked_ = false;
        root_confirm_instance_uuid_ = r.instance_uuid;
        ImGui::OpenPopup("Enable Developer Root Access##QivRootConfirm");
        open_root_confirm_popup_ = false;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const auto [cw, ch] = compute_modal_bounds(vp->WorkSize.x, vp->WorkSize.y, 580.0f, 380.0f, sc);
    (void)ch;
    ImGui::SetNextWindowSize(ImVec2(cw, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Enable Developer Root Access##QivRootConfirm", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        if (root_confirm_instance_uuid_ != r.instance_uuid) {
            root_confirm_checked_ = false;
            root_confirm_instance_uuid_ = r.instance_uuid;
        }
        const std::string summary = format_root_confirmation_summary(r);
        ImGui::TextWrapped("%s", summary.c_str());
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::Checkbox(
            "I understand root controls all data in this developer workspace and confirm enabling it for this instance",
            &root_confirm_checked_);
        ImGui::Spacing();
        const bool confirm_ok = root_confirm_checked_ && can_trigger_enable_root(r);
        ImGui::BeginDisabled(!confirm_ok);
        if (primary_accent_button("Confirm & Enable Root##QivRootConfirmOk",
                                  ImVec2(190.0f * sc, 30.0f * sc))) {
            state.pending_ui_action.kind = HudUiActionKind::RequestEnableRoot;
            state.pending_ui_action.target_instance_id =
                !state.settings_draft.instance_id.empty()
                    ? state.settings_draft.instance_id
                    : state.active_instance_id;
            root_confirm_checked_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel##QivRootConfirmCancel", ImVec2(96.0f * sc, 30.0f * sc))) {
            root_confirm_checked_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (open_root_remove_popup_) {
        root_remove_checked_ = false;
        root_remove_instance_uuid_ = r.instance_uuid;
        ImGui::OpenPopup("Remove Developer Workspace?##QivRootRemove");
        open_root_remove_popup_ = false;
    }

    const auto [rw, rh] = compute_modal_bounds(vp->WorkSize.x, vp->WorkSize.y, 520.0f, 280.0f, sc);
    (void)rh;
    ImGui::SetNextWindowSize(ImVec2(rw, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Remove Developer Workspace?##QivRootRemove", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        if (root_remove_instance_uuid_ != r.instance_uuid) {
            root_remove_checked_ = false;
            root_remove_instance_uuid_ = r.instance_uuid;
        }
        const std::string ws_sz = format_gib(r.developer_workspace_bytes);
        const std::string name = sanitize_summary_field(r.instance_display_name, "Android Device");
        ImGui::TextWrapped(
            "This permanently deletes the isolated developer workspace (%s) for \"%s\" (UUID: %s). "
            "All apps and data stored inside Developer mode will be lost. Your Stock instance remains untouched.",
            ws_sz.c_str(),
            name.c_str(),
            sanitize_summary_field(r.instance_uuid, "unknown").c_str());
        ImGui::Spacing();
        ImGui::Checkbox(
            "I understand this permanently deletes the developer workspace data and cannot be undone.",
            &root_remove_checked_);
        ImGui::Spacing();
        const bool rm_ok = root_remove_checked_ && can_trigger_remove_dev_workspace(r);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.82f, 0.16f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.12f, 0.12f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        ImGui::BeginDisabled(!rm_ok);
        if (ImGui::Button("Delete Developer Workspace##QivRootRemoveOk",
                          ImVec2(215.0f * sc, 30.0f * sc))) {
            state.pending_ui_action.kind = HudUiActionKind::RemoveDeveloperWorkspace;
            state.pending_ui_action.target_instance_id =
                !state.settings_draft.instance_id.empty()
                    ? state.settings_draft.instance_id
                    : state.active_instance_id;
            root_remove_checked_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        if (ImGui::Button("Cancel##QivRootRemoveCancel", ImVec2(96.0f * sc, 30.0f * sc))) {
            root_remove_checked_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace qiv::shell
