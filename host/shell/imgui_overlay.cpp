// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/imgui_overlay.hpp"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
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

void populate_draft_from_card(HudSettingsDraft& draft, const HudInstanceCard& card) {
    draft.instance_id = card.id;
    draft.display_name = card.display_name;
    draft.vcpus = card.vcpus;
    draft.ram_mb = card.ram_mb;
    draft.width = card.width;
    draft.height = card.height;
    draft.dpi = card.dpi;
    draft.audio_enabled = card.audio_enabled;
    draft.net_mode = card.net_mode;
    draft.wifi_ssid = card.wifi_ssid;
    draft.carrier_name = card.carrier_name;
    draft.carrier_mcc_mnc = card.carrier_mcc_mnc;
    draft.imei = card.imei;
    draft.gms_enabled = card.gms_enabled;
    draft.gms_ever_booted = card.gms_ever_booted;
    draft.dirty = false;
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

bool begin_setting_card(const char* id, float height = 66.0f) {
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));
    const bool open = ImGui::BeginChild(id, ImVec2(-1.0f, height), ImGuiChildFlags_Border);
    ImGui::PopStyleVar(2);
    return open;
}

} // namespace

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

    fonts_ = load_fluent_fonts(1.0f);
    apply_fluent_theme(false);
    applied_dark_theme_ = false;

    if (!ImGui_ImplWin32_Init(hwnd)) {
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX11_Init(device, context)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    initialized_ = true;
    return true;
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
    return initialized_ && ImGui::GetIO().WantCaptureMouse;
}

bool ImGuiOverlay::wants_keyboard() const noexcept {
    return initialized_ && ImGui::GetIO().WantCaptureKeyboard;
}

void ImGuiOverlay::render_top_control_bar(HudState& state) {
    if (!state.toolbar_visible) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float bar_h = static_cast<float>(state.top_bar_height > 0u
                                               ? state.top_bar_height
                                               : kDefaultTopBarHeight);

    ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, bar_h), ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 5.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 4.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 4.0f));

    constexpr ImGuiWindowFlags kTopBarFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    if (ImGui::Begin("##QivFluentTopBar", nullptr, kTopBarFlags)) {
        // Left: Instance badge pill.
        const std::string tab_label =
            state.active_instance_name.empty() ? "QivPlayer" : state.active_instance_name;
        const ImVec4 tab_bg = state.dark_theme
                                  ? ImVec4(0.18f, 0.25f, 0.42f, 1.0f)
                                  : ImVec4(0.90f, 0.94f, 1.00f, 1.0f);
        const ImVec4 tab_fg = state.dark_theme
                                  ? ImVec4(0.75f, 0.88f, 1.00f, 1.0f)
                                  : ImVec4(0.11f, 0.30f, 0.78f, 1.0f);
        draw_pill_badge(tab_label.c_str(), tab_bg, tab_fg);

        if (state.input.active) {
            ImGui::SameLine(0.0f, 10.0f);
            if (ImGui::Button("Back")) {
                state.pending_nav_action = HudNavAction::Back;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Android Back (Esc / Right-Click)"); }

            ImGui::SameLine();
            if (ImGui::Button("Home")) {
                state.pending_nav_action = HudNavAction::Home;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Android Home"); }

            ImGui::SameLine();
            if (ImGui::Button("Apps")) {
                state.pending_nav_action = HudNavAction::Recents;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Recent Apps / Overview"); }

            ImGui::SameLine(0.0f, 10.0f);
            if (ImGui::Button(state.input.aim_locked ? "Aim: ON" : "Aim")) {
                state.pending_nav_action = HudNavAction::ToggleAimLock;
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Toggle FPS Aim Lock (F1)"); }

            ImGui::SameLine();
            if (ImGui::Button("Vol-")) {
                state.pending_nav_action = HudNavAction::VolumeDown;
            }
            ImGui::SameLine();
            if (ImGui::Button("Vol+")) {
                state.pending_nav_action = HudNavAction::VolumeUp;
            }
        }

        // Right-aligned management controls: Play Store status, Instances, Settings, Tools menu.
        const float right_cluster_w = 345.0f;
        const float avail_x = ImGui::GetWindowWidth();
        if (avail_x > right_cluster_w + 340.0f) {
            ImGui::SameLine(avail_x - right_cluster_w);
        } else {
            ImGui::SameLine(0.0f, 12.0f);
        }

        if (state.gms.installing) {
            char gms_prog[40]{};
            std::snprintf(gms_prog, sizeof(gms_prog), "Play %.0f%%", state.gms.progress * 100.0f);
            if (primary_accent_button(gms_prog)) {
                state.gms.target_instance_id = state.active_instance_id;
                state.show_gms_modal = true;
            }
        } else if (state.gms.enabled_for_instance && state.gms.overlay_present) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.11f, 0.56f, 0.30f, 1.0f));
            if (ImGui::Button("Google Play OK")) {
                state.gms.target_instance_id = state.active_instance_id;
                state.show_gms_modal = true;
            }
            ImGui::PopStyleColor();
        } else {
            if (primary_accent_button("Google Play")) {
                state.gms.target_instance_id = state.active_instance_id;
                state.show_gms_modal = true;
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("1-Click Google Play Store Overlay Installer");
        }

        ImGui::SameLine();
        if (ImGui::Button("Instances")) {
            state.show_instances_modal = !state.show_instances_modal;
            if (state.show_instances_modal) {
                state.pending_ui_action.kind = HudUiActionKind::RefreshInstances;
            }
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Multi-Instance Device Manager"); }

        ImGui::SameLine();
        if (ImGui::Button("Settings")) {
            for (const auto& card : state.instances) {
                if (card.id == state.active_instance_id) {
                    populate_draft_from_card(state.settings_draft, card);
                    break;
                }
            }
            state.show_settings_modal = true;
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Device Settings"); }

        ImGui::SameLine();
        if (ImGui::Button("Tools")) {
            ImGui::OpenPopup("##QivToolsDropdown");
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("More tools & device controls"); }

        if (ImGui::BeginPopup("##QivToolsDropdown")) {
            if (ImGui::MenuItem("APK Installation...")) {
                state.pending_ui_action.kind = HudUiActionKind::InstallApk;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::MenuItem("Screenshot", "F12")) {
                state.pending_ui_action.kind = HudUiActionKind::TakeScreenshot;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            if (ImGui::MenuItem("Disk Cleanup (fstrim)")) {
                state.pending_ui_action.kind = HudUiActionKind::DiskCleanup;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Wake / Power")) {
                state.pending_nav_action = HudNavAction::Power;
            }
            if (ImGui::MenuItem("Restart Device")) {
                state.pending_ui_action.kind = HudUiActionKind::RestartDevice;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
            }
            ImGui::Separator();
            bool hud_vis = state.visible;
            if (ImGui::MenuItem("Telemetry HUD", "F2", &hud_vis)) {
                state.visible = hud_vis;
            }
            bool dark = state.dark_theme;
            if (ImGui::MenuItem("Dark Theme", nullptr, &dark)) {
                state.dark_theme = dark;
            }
            ImGui::EndPopup();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
}

void ImGuiOverlay::render_telemetry_hud(HudState& state) {
    if (!state.visible) {
        return;
    }

    const float top_y = static_cast<float>(state.top_bar_height) + 12.0f;
    ImGui::SetNextWindowPos(ImVec2(14.0f, top_y), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(430.0f, 360.0f), ImGuiCond_FirstUseEver);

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
            ImGui::Text("ZRAM LZ4 Used: %.1f MiB",
                        static_cast<double>(state.memory.guest_zram_used_kb) / 1024.0);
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
                ImGui::Text("Mode: UI Cursor (F1 Aim Lock | F2 HUD | F12 Screenshot)");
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
    // Top action row: [+ New] [Batch] [Refresh] ... [Search] [Theme]
    if (primary_accent_button("+ New", ImVec2(96.0f, 32.0f))) {
        const size_t next_idx = state.instances.size();
        std::snprintf(new_instance_name_, sizeof(new_instance_name_),
                      "QivPlayer %zu", next_idx + 1u);
        ImGui::OpenPopup("##QivCreateInstancePopup");
    }
    ImGui::SameLine();
    if (ImGui::Button(batch_mode_ ? "Batch: Done" : "Batch", ImVec2(96.0f, 32.0f))) {
        batch_mode_ = !batch_mode_;
        if (!batch_mode_) {
            batch_selected_ids_.clear();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh", ImVec2(78.0f, 32.0f))) {
        state.pending_ui_action.kind = HudUiActionKind::RefreshInstances;
    }

    if (batch_mode_ && !batch_selected_ids_.empty()) {
        ImGui::SameLine();
        char launch_lbl[48]{};
        std::snprintf(launch_lbl, sizeof(launch_lbl), "Launch Selected (%zu)",
                      batch_selected_ids_.size());
        if (primary_accent_button(launch_lbl, ImVec2(158.0f, 32.0f))) {
            state.pending_ui_action.kind = HudUiActionKind::LaunchInstance;
            state.pending_ui_action.target_instance_id = batch_selected_ids_.front();
            state.pending_ui_action.batch_instance_ids = batch_selected_ids_;
            batch_selected_ids_.clear();
        }
    }

    ImGui::SameLine();
    ImGui::SetNextItemWidth(190.0f);
    ImGui::InputTextWithHint("##InstSearch", "Search devices...", search_buf_, sizeof(search_buf_));

    ImGui::SameLine();
    if (ImGui::Button(state.dark_theme ? "Light" : "Dark", ImVec2(60.0f, 32.0f))) {
        state.dark_theme = !state.dark_theme;
    }

    if (!standalone_window) {
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(64.0f, 32.0f))) {
            state.show_instances_modal = false;
        }
    }

    if (ImGui::BeginPopupModal("##QivCreateInstancePopup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Create New Android 16 Instance");
        ImGui::Spacing();
        ImGui::SetNextItemWidth(280.0f);
        ImGui::InputText("Device Name", new_instance_name_, sizeof(new_instance_name_));
        ImGui::Spacing();
        if (primary_accent_button("Create", ImVec2(110.0f, 30.0f))) {
            state.pending_ui_action.kind = HudUiActionKind::CreateInstance;
            state.pending_ui_action.new_name = new_instance_name_;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 30.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Scrollable instance cards list.
    const float list_h = standalone_window ? -1.0f : 410.0f;
    ImGui::BeginChild("##QivInstanceCardsList", ImVec2(0.0f, list_h), ImGuiChildFlags_None);

    const std::string_view filter(search_buf_);
    for (const auto& card : state.instances) {
        if (!contains_case_insensitive(card.display_name, filter) &&
            !contains_case_insensitive(card.id, filter)) {
            continue;
        }

        ImGui::PushID(card.id.c_str());
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));

        if (ImGui::BeginChild("##Card", ImVec2(-1.0f, 104.0f), ImGuiChildFlags_Border)) {
            if (batch_mode_) {
                auto it = std::find(batch_selected_ids_.begin(), batch_selected_ids_.end(), card.id);
                bool checked = (it != batch_selected_ids_.end());
                if (ImGui::Checkbox("##sel", &checked)) {
                    if (checked && it == batch_selected_ids_.end()) {
                        batch_selected_ids_.push_back(card.id);
                    } else if (!checked && it != batch_selected_ids_.end()) {
                        batch_selected_ids_.erase(it);
                    }
                }
                ImGui::SameLine();
            }

            // Left status tile (MuMu-inspired rounded thumbnail badge showing #index & state).
            const ImVec4 thumb_bg = card.running
                                        ? ImVec4(0.11f, 0.25f, 0.52f, 1.0f)
                                        : ImVec4(0.17f, 0.21f, 0.28f, 1.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, thumb_bg);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
            if (ImGui::BeginChild("##Thumb", ImVec2(144.0f, 78.0f), ImGuiChildFlags_None)) {
                ImGui::SetCursorPos(ImVec2(8.0f, 6.0f));
                char idx_tag[24]{};
                std::snprintf(idx_tag, sizeof(idx_tag), "# %u", card.index);
                draw_pill_badge(idx_tag, ImVec4(0.0f, 0.0f, 0.0f, 0.45f), ImVec4(1.0f, 1.0f, 1.0f, 0.95f));

                ImGui::SetCursorPos(ImVec2(10.0f, 52.0f));
                if (card.active_in_window) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.62f, 1.0f), "Running (Active)");
                } else if (card.running) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.62f, 1.0f), "Running");
                } else {
                    ImGui::TextColored(ImVec4(0.82f, 0.86f, 0.92f, 0.90f), "Powered Off");
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();

            ImGui::SameLine(0.0f, 16.0f);

            // Center metadata column.
            ImGui::BeginGroup();
            if (fonts_.title != nullptr) {
                ImGui::PushFont(fonts_.title);
            }
            ImGui::TextUnformatted(card.display_name.c_str());
            if (fonts_.title != nullptr) {
                ImGui::PopFont();
            }

            // Pill badges row: [Android 16] [4 Cores] [4 GB] [Wi-Fi / Ethernet] [Play Store]
            const ImVec4 a16_bg = ImVec4(0.09f, 0.24f, 0.36f, 1.0f);
            const ImVec4 a16_fg = ImVec4(0.95f, 0.98f, 1.00f, 1.0f);
            const ImVec4 neutral_bg = state.dark_theme
                                          ? ImVec4(0.22f, 0.24f, 0.29f, 1.0f)
                                          : ImVec4(0.93f, 0.94f, 0.96f, 1.0f);
            const ImVec4 neutral_fg = state.dark_theme
                                          ? ImVec4(0.88f, 0.90f, 0.94f, 1.0f)
                                          : ImVec4(0.24f, 0.28f, 0.34f, 1.0f);

            draw_pill_badge("Android 16", a16_bg, a16_fg);
            ImGui::SameLine(0.0f, 6.0f);
            char cores_buf[24]{};
            std::snprintf(cores_buf, sizeof(cores_buf), "%u Cores", card.vcpus);
            draw_pill_badge(cores_buf, neutral_bg, neutral_fg);
            ImGui::SameLine(0.0f, 6.0f);
            char ram_buf[24]{};
            std::snprintf(ram_buf, sizeof(ram_buf), "%.1f GB",
                          static_cast<double>(card.ram_mb) / 1024.0);
            draw_pill_badge(ram_buf, neutral_bg, neutral_fg);
            ImGui::SameLine(0.0f, 6.0f);
            draw_pill_badge(card.net_mode == "ethernet" ? "Ethernet" : "Wi-Fi",
                            neutral_bg, neutral_fg);
            if (card.gms_enabled) {
                ImGui::SameLine(0.0f, 6.0f);
                draw_pill_badge("Play Store",
                                ImVec4(0.11f, 0.48f, 0.28f, 1.0f),
                                ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            }

            // Resolution + DPI + ADB port subtitle.
            ImGui::TextDisabled("%u x %u   |   %u DPI   |   ADB 127.0.0.1:%u",
                                card.width, card.height, card.dpi, card.adb_port);
            ImGui::EndGroup();

            // Right actions: [Launch] [...]
            const float card_w = ImGui::GetWindowWidth();
            ImGui::SetCursorPos(ImVec2(std::max(card_w - 146.0f, 420.0f), 32.0f));
            if (card.running) {
                ImGui::BeginDisabled();
                ImGui::Button("Active", ImVec2(82.0f, 34.0f));
                ImGui::EndDisabled();
            } else {
                if (primary_accent_button("Launch", ImVec2(82.0f, 34.0f))) {
                    state.pending_ui_action.kind = HudUiActionKind::LaunchInstance;
                    state.pending_ui_action.target_instance_id = card.id;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("...", ImVec2(34.0f, 34.0f))) {
                ImGui::OpenPopup("##InstCardMenu");
            }
            if (ImGui::BeginPopup("##InstCardMenu")) {
                if (ImGui::MenuItem("Device Settings")) {
                    populate_draft_from_card(state.settings_draft, card);
                    state.show_settings_modal = true;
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
                ImGui::BeginDisabled(card.running || card.id == "default");
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0.18f, 0.18f, 1.0f));
                if (ImGui::MenuItem("Delete")) {
                    delete_target_id_ = card.id;
                    delete_target_name_ = card.display_name;
                    open_delete_popup_ = true;
                }
                ImGui::PopStyleColor();
                ImGui::EndDisabled();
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

void ImGuiOverlay::render_settings_modal(HudState& state) {
    if (!state.show_settings_modal) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 modal_sz(std::min(820.0f, vp->WorkSize.x - 40.0f),
                          std::min(560.0f, vp->WorkSize.y - 60.0f));
    ImGui::SetNextWindowPos(
        ImVec2(vp->WorkPos.x + (vp->WorkSize.x - modal_sz.x) * 0.5f,
               vp->WorkPos.y + (vp->WorkSize.y - modal_sz.y) * 0.5f),
        ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(modal_sz, ImGuiCond_Appearing);

    if (!ImGui::Begin("Device Settings##QivSettings", &state.show_settings_modal,
                      ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    static constexpr const char* kTabs[] = {
        "Performance",
        "Display",
        "Sound",
        "Disk",
        "Network",
        "Model",
        "Google Play",
        "Shortcuts",
    };

    // Left Navigation Sidebar.
    ImGui::BeginChild("##SettingsSidebar", ImVec2(176.0f, -44.0f), ImGuiChildFlags_None);
    for (int i = 0; i < 8; ++i) {
        const bool selected = (settings_tab_ == i);
        if (selected) {
            // Subtle blue left accent bar matching Windows 11 Settings style.
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(
                ImVec2(p.x, p.y + 5.0f),
                ImVec2(p.x + 3.5f, p.y + 27.0f),
                IM_COL32(37, 99, 235, 255), 2.0f);
        }
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6.0f);
        if (ImGui::Selectable(kTabs[i], selected, 0, ImVec2(160.0f, 32.0f))) {
            settings_tab_ = i;
        }
    }
    ImGui::EndChild();

    ImGui::SameLine(0.0f, 14.0f);

    // Right Card-Row Content Pane.
    ImGui::BeginChild("##SettingsContent", ImVec2(0.0f, -44.0f), ImGuiChildFlags_None);
    if (fonts_.title != nullptr) {
        ImGui::PushFont(fonts_.title);
    }
    ImGui::TextUnformatted(kTabs[settings_tab_]);
    if (fonts_.title != nullptr) {
        ImGui::PopFont();
    }
    ImGui::Spacing();

    auto& d = state.settings_draft;
    if (settings_tab_ == 0) {
        // Performance
        if (begin_setting_card("##PerfPreset", 76.0f)) {
            ImGui::TextUnformatted("CPU Cores");
            ImGui::TextDisabled("Allocated WHPX virtual CPU count (applied on next launch).");
            ImGui::SameLine(ImGui::GetWindowWidth() - 190.0f);
            int vcpus = static_cast<int>(d.vcpus);
            ImGui::SetNextItemWidth(170.0f);
            if (ImGui::SliderInt("##vcpus", &vcpus, 2, 8, "%d Cores")) {
                d.vcpus = static_cast<uint32_t>(vcpus);
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##PerfRam", 76.0f)) {
            ImGui::TextUnformatted("Memory Allocation");
            ImGui::TextDisabled("Dynamic 64 MiB WHPX slab ceiling for this Android instance.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 190.0f);
            int ram_gb = static_cast<int>(d.ram_mb / 1024u);
            ImGui::SetNextItemWidth(170.0f);
            if (ImGui::SliderInt("##ram", &ram_gb, 2, 8, "%d GB")) {
                d.ram_mb = static_cast<uint32_t>(ram_gb) * 1024u;
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##PerfRenderer", 68.0f)) {
            ImGui::TextUnformatted("Graphics Renderer");
            ImGui::TextDisabled("Zero-copy DXGI <-> Vulkan / ANGLE D3D11 paravirt pipeline.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 190.0f);
            ImGui::TextColored(ImVec4(0.15f, 0.39f, 0.92f, 1.0f),
                               state.gfx.vulkan_active ? "Vulkan 1.3 + ANGLE" : "ANGLE D3D11");
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 1) {
        // Display
        if (begin_setting_card("##DispRes", 76.0f)) {
            ImGui::TextUnformatted("Resolution & DPI");
            ImGui::TextDisabled("Guest HWC3 display mode configured via instance profile (applied on boot).");
            ImGui::SameLine(ImGui::GetWindowWidth() - 210.0f);
            ImGui::Text("%u x %u (%u DPI)", d.width, d.height, d.dpi);
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##DispVsync", 68.0f)) {
            ImGui::TextUnformatted("Presentation VSync");
            ImGui::TextDisabled("Synchronize DXGI Flip-Discard presentation to display refresh.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 90.0f);
            ImGui::Checkbox("##vsync", &state.vsync);
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##DispTheme", 68.0f)) {
            ImGui::TextUnformatted("Appearance Theme");
            ImGui::TextDisabled("Switch QivPlayer control bar and settings between Light and Dark.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 120.0f);
            ImGui::Checkbox("Dark Mode", &state.dark_theme);
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 2) {
        // Sound
        if (begin_setting_card("##SoundEnable", 72.0f)) {
            ImGui::TextUnformatted("Guest Audio Output (WASAPI)");
            ImGui::TextDisabled("Low-latency paravirt PCM playback via QivAudioDevice.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 110.0f);
            if (ImGui::Checkbox("Enabled##audio", &d.audio_enabled)) {
                d.dirty = true;
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 3) {
        // Disk
        if (begin_setting_card("##DiskCleanupCard", 82.0f)) {
            ImGui::TextUnformatted("Sparse Userdata Disk Optimization");
            ImGui::TextDisabled("Trigger Android fstrim to reclaim unused blocks inside userdata.ext4.img.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 160.0f);
            if (ImGui::Button("Run Disk Cleanup", ImVec2(144.0f, 30.0f))) {
                state.pending_ui_action.kind = HudUiActionKind::DiskCleanup;
                state.pending_ui_action.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 4) {
        // Network
        if (begin_setting_card("##NetModeCard", 78.0f)) {
            ImGui::TextUnformatted("Network Transport Mode");
            ImGui::TextDisabled("Virtual Wi-Fi (recommended) or direct Ethernet bridge.");
            ImGui::SameLine(ImGui::GetWindowWidth() - 180.0f);
            int mode_idx = (d.net_mode == "ethernet") ? 1 : 0;
            const char* modes[] = { "Virtual Wi-Fi", "Ethernet (eth0)" };
            ImGui::SetNextItemWidth(164.0f);
            if (ImGui::Combo("##netmode", &mode_idx, modes, 2)) {
                d.net_mode = (mode_idx == 1) ? "ethernet" : "wifi";
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##WifiSsidCard", 82.0f)) {
            ImGui::TextUnformatted("Virtual Wi-Fi SSID");
            ImGui::TextDisabled("Shown in Android Settings -> Network & internet (1..32 ASCII chars).");
            char ssid_buf[40]{};
            copy_str_to_buf(ssid_buf, sizeof(ssid_buf), d.wifi_ssid);
            ImGui::SetNextItemWidth(260.0f);
            if (ImGui::InputText("##wifissid", ssid_buf, sizeof(ssid_buf))) {
                d.wifi_ssid = ssid_buf;
                d.dirty = true;
            }
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 5) {
        // Model & SIM
        if (begin_setting_card("##ModelNameCard", 82.0f)) {
            ImGui::TextUnformatted("Instance Friendly Name");
            ImGui::TextDisabled("Sets Android DEVICE_NAME (base Build.MODEL stays 'QivPlayer').");
            char name_buf[64]{};
            copy_str_to_buf(name_buf, sizeof(name_buf), d.display_name);
            ImGui::SetNextItemWidth(260.0f);
            if (ImGui::InputText("##devname", name_buf, sizeof(name_buf))) {
                d.display_name = name_buf;
                d.dirty = true;
            }
        }
        ImGui::EndChild();
        ImGui::Spacing();

        if (begin_setting_card("##SimCarrierCard", 82.0f)) {
            ImGui::TextUnformatted("Virtual SIM Carrier");
            ImGui::TextDisabled("Reported by QivPlayer's AIDL Radio HAL in Settings -> SIMs.");
            static constexpr const char* kCarrierNames[] = { "T-Mobile", "ATT", "Verizon", "Vodafone" };
            static constexpr const char* kCarrierMcc[]   = { "310260",   "310410", "311480", "23415" };
            int cur_carrier = 0;
            for (int c = 0; c < 4; ++c) {
                if (d.carrier_name == kCarrierNames[c]) {
                    cur_carrier = c;
                    break;
                }
            }
            ImGui::SetNextItemWidth(200.0f);
            if (ImGui::Combo("##carrier", &cur_carrier, kCarrierNames, 4)) {
                d.carrier_name = kCarrierNames[cur_carrier];
                d.carrier_mcc_mnc = kCarrierMcc[cur_carrier];
                d.dirty = true;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("MCC/MNC: %s", d.carrier_mcc_mnc.c_str());
        }
        ImGui::EndChild();
    } else if (settings_tab_ == 6) {
        // Google Play
        if (begin_setting_card("##GmsSettingsCard", 120.0f)) {
            ImGui::TextUnformatted("Google Play Store Read-Only Overlay");
            ImGui::TextDisabled("Clean AOSP 16 image remains untouched. User-consented Play Store\n"
                                "overlay mounts read-only on /system/product at boot.");
            ImGui::Spacing();
            if (primary_accent_button("Open Google Play Installer...", ImVec2(220.0f, 30.0f))) {
                state.gms.target_instance_id =
                    d.instance_id.empty() ? state.active_instance_id : d.instance_id;
                state.gms.enabled_for_instance = d.gms_enabled;
                state.gms.instance_gms_ever_booted = d.gms_ever_booted;
                state.show_gms_modal = true;
            }
            if (d.gms_enabled) {
                ImGui::SameLine();
                if (ImGui::Button("Disable for Instance", ImVec2(160.0f, 30.0f))) {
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
        if (begin_setting_card("##ShortcutsCard", 160.0f)) {
            ImGui::TextUnformatted("Keyboard Shortcuts");
            ImGui::Spacing();
            ImGui::BulletText("F1  : Toggle FPS Aim Lock");
            ImGui::BulletText("F2  : Toggle Host Telemetry HUD");
            ImGui::BulletText("F12 : Capture PNG Screenshot");
            ImGui::BulletText("Esc / Right-Click : Android Back");
            ImGui::BulletText("Home : Android Home");
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();

    // Footer bar.
    ImGui::Separator();
    ImGui::TextDisabled("Hardware and network changes apply on next instance restart.");
    ImGui::SameLine(ImGui::GetWindowWidth() - 210.0f);
    if (ImGui::Button("Cancel", ImVec2(90.0f, 30.0f))) {
        state.show_settings_modal = false;
    }
    ImGui::SameLine();
    if (primary_accent_button("Save", ImVec2(96.0f, 30.0f))) {
        state.pending_ui_action.kind = HudUiActionKind::SaveSettings;
        state.pending_ui_action.target_instance_id =
            d.instance_id.empty() ? state.active_instance_id : d.instance_id;
        state.pending_ui_action.settings = d;
        state.show_settings_modal = false;
    }

    ImGui::End();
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
    ImGui::SetNextWindowPos(
        ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
        ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(580.0f, 410.0f), ImGuiCond_Appearing);

    if (!ImGui::Begin("Install Google Play Store##QivGmsModal", &state.show_gms_modal,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize)) {
        ImGui::End();
        return;
    }

    if (fonts_.title != nullptr) {
        ImGui::PushFont(fonts_.title);
    }
    ImGui::TextUnformatted("Google Play Store (1-Click Read-Only Overlay)");
    if (fonts_.title != nullptr) {
        ImGui::PopFont();
    }
    ImGui::Spacing();

    ImGui::BeginChild("##GmsDisclaimerBox", ImVec2(-1.0f, 118.0f), ImGuiChildFlags_Border);
    ImGui::TextWrapped(
        "QivPlayer ships a 100%% clean, legally compliant AOSP 16 base system image "
        "with zero bundled proprietary Google binaries.\n\n"
        "By proceeding, you instruct QivPlayer to download Google's official Android 16 "
        "Google Play x86_64 SDK image directly from dl.google.com (or import a local "
        "GApps ZIP you provide) on your behalf for local personal/testing use. "
        "You are responsible for complying with the Google Terms of Service and Android SDK License.");
    ImGui::EndChild();
    ImGui::Spacing();

    ImGui::Checkbox("I understand and accept the Google Terms of Service & liability disclaimer",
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
            ImGui::TextDisabled("Selected: %s", state.gms.local_zip_path.c_str());
        }
    }

    ImGui::Spacing();
    if (state.gms.installing) {
        ImGui::ProgressBar(state.gms.progress, ImVec2(-1.0f, 22.0f));
        ImGui::TextDisabled("%s", state.gms.stage_text.c_str());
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

    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - 46.0f);
    ImGui::Separator();
    if (state.gms.installing) {
        if (ImGui::Button("Cancel Download", ImVec2(140.0f, 30.0f))) {
            state.pending_ui_action.kind = HudUiActionKind::CancelGmsInstall;
        }
    } else {
        const bool can_start = state.gms.disclaimer_accepted &&
                               (!state.gms.use_local_zip || !state.gms.local_zip_path.empty());
        ImGui::BeginDisabled(!can_start);
        const char* btn_label = state.gms.overlay_present
                                    ? "Enable / Reinstall Play Store"
                                    : "Accept & Install Play Store";
        if (primary_accent_button(btn_label, ImVec2(230.0f, 30.0f))) {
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
            if (ImGui::Button("Restart Now", ImVec2(118.0f, 30.0f))) {
                state.pending_ui_action.kind = HudUiActionKind::RestartDevice;
                state.pending_ui_action.target_instance_id = state.active_instance_id;
                state.show_gms_modal = false;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(90.0f, 30.0f))) {
            state.show_gms_modal = false;
        }
    }

    ImGui::End();
}

void ImGuiOverlay::render_boot_splash(HudState& state) {
    if (!state.boot.active) {
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float bar_h = state.toolbar_visible ? static_cast<float>(state.top_bar_height) : 0.0f;
    const ImVec2 area_pos(vp->WorkPos.x, vp->WorkPos.y + bar_h);
    const ImVec2 area_size(vp->WorkSize.x, std::max(1.0f, vp->WorkSize.y - bar_h));

    // Full-viewport backdrop behind the centered Fluent loading card.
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
        const float card_w = std::min(460.0f, std::max(280.0f, area_size.x - 48.0f));
        const float card_h = state.boot.failed ? 250.0f : 210.0f;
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

        ImGui::SetCursorScreenPos(ImVec2(card_pos.x + 28.0f, card_pos.y + 24.0f));
        ImGui::BeginGroup();

        // Crisp accent emblem pill + title.
        const ImVec2 badge_min = ImGui::GetCursorScreenPos();
        const ImVec2 badge_max(badge_min.x + 42.0f, badge_min.y + 42.0f);
        dl->AddRectFilled(badge_min, badge_max, IM_COL32(0, 120, 212, 255), 10.0f);
        dl->AddText(
            ImVec2(badge_min.x + 9.0f, badge_min.y + 13.0f),
            IM_COL32(255, 255, 255, 255),
            "QIV");
        ImGui::Dummy(ImVec2(42.0f, 42.0f));
        ImGui::SameLine(0.0f, 14.0f);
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

        ImGui::Dummy(ImVec2(0.0f, 20.0f));

        if (!state.boot.failed) {
            const float bar_w = card_w - 56.0f;
            const float bar_height = 8.0f;
            const ImVec2 track_min = ImGui::GetCursorScreenPos();
            const ImVec2 track_max(track_min.x + bar_w, track_min.y + bar_height);
            const ImU32 track_col = state.dark_theme
                                        ? IM_COL32(48, 56, 72, 255)
                                        : IM_COL32(230, 235, 242, 255);
            const ImU32 fill_col = state.dark_theme
                                       ? IM_COL32(96, 205, 255, 255)
                                       : IM_COL32(0, 120, 212, 255);
            dl->AddRectFilled(track_min, track_max, track_col, 4.0f);

            const float clamped = std::clamp(state.boot.progress, 0.04f, 1.0f);
            const float fill_w = bar_w * clamped;
            dl->AddRectFilled(
                track_min,
                ImVec2(track_min.x + fill_w, track_max.y),
                fill_col,
                4.0f);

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
                        4.0f);
                }
            }
            ImGui::Dummy(ImVec2(bar_w, bar_height + 10.0f));

            const char* stage_txt = state.boot.stage_text.empty()
                                        ? "Starting Android 16..."
                                        : state.boot.stage_text.c_str();
            ImGui::TextUnformatted(stage_txt);
            ImGui::TextColored(muted, "Progress: %.0f%%  —  Window remains responsive while booting.",
                               static_cast<double>(clamped * 100.0f));
        } else {
            ImGui::PushTextWrapPos(card_pos.x + card_w - 28.0f);
            ImGui::TextColored(
                ImVec4(0.84f, 0.19f, 0.19f, 1.0f),
                "Startup Failed: %s",
                state.boot.error_text.empty() ? "Unknown initialization error" : state.boot.error_text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0.0f, 16.0f));
            if (ImGui::Button("Open Device Manager", ImVec2(172.0f, 32.0f))) {
                state.show_instances_modal = true;
            }
            ImGui::SameLine(0.0f, 10.0f);
            if (ImGui::Button("Close", ImVec2(92.0f, 32.0f))) {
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
    const float w = std::min(520.0f, vp->WorkSize.x - 40.0f);
    ImGui::SetNextWindowPos(
        ImVec2(vp->WorkPos.x + (vp->WorkSize.x - w) * 0.5f,
               vp->WorkPos.y + vp->WorkSize.y - 54.0f),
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

void ImGuiOverlay::render(HudState& state) {
    if (!initialized_) {
        return;
    }

    if (state.dark_theme != applied_dark_theme_) {
        apply_fluent_theme(state.dark_theme);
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
            ImGui::TextUnformatted("QivPlayer — Device Manager");
            if (fonts_.title != nullptr) {
                ImGui::PopFont();
            }
            ImGui::Spacing();
            render_device_manager_content(state, true);
        }
        ImGui::End();
        ImGui::PopStyleVar(2);
    } else {
        render_top_control_bar(state);
        render_boot_splash(state);
        render_telemetry_hud(state);

        if (state.show_instances_modal) {
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            const ImVec2 sz(std::min(780.0f, vp->WorkSize.x - 40.0f),
                            std::min(520.0f, vp->WorkSize.y - 60.0f));
            ImGui::SetNextWindowPos(
                ImVec2(vp->WorkPos.x + (vp->WorkSize.x - sz.x) * 0.5f,
                       vp->WorkPos.y + (vp->WorkSize.y - sz.y) * 0.5f),
                ImGuiCond_Appearing);
            ImGui::SetNextWindowSize(sz, ImGuiCond_Appearing);
            if (ImGui::Begin("Devices##QivInstancesModal", &state.show_instances_modal,
                             ImGuiWindowFlags_NoCollapse)) {
                render_device_manager_content(state, false);
            }
            ImGui::End();
        }
    }

    render_settings_modal(state);
    render_gms_modal(state);
    render_toast(state);

    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

void ImGuiOverlay::shutdown() noexcept {
    if (!initialized_) {
        return;
    }
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    initialized_ = false;
    fonts_ = {};
}

} // namespace qiv::shell
