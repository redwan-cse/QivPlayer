// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/imgui_overlay.hpp"

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <string>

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

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;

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

void ImGuiOverlay::render(HudState& state) {
    if (!initialized_) {
        return;
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    if (state.visible) {
        ImGui::SetNextWindowPos(ImVec2(16.0f, 44.0f), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(430.0f, 360.0f), ImGuiCond_FirstUseEver);

        if (ImGui::Begin("QivPlayer - Host Telemetry")) {
        ImGui::Text("Presentation: DXGI 1.3 Flip-Discard (MaxLatency=1)");
        ImGui::Text("FPS: %.1f   |   p50: %.2f ms   |   p99: %.2f ms",
                    state.fps, state.p50_ms, state.p99_ms);
        ImGui::Checkbox("VSync", &state.vsync);
        ImGui::SameLine();
        ImGui::TextDisabled(state.tearing_supported ? "(Tearing supported)" : "(Tearing unavailable)");

        if (state.gfx.active) {
            ImGui::SeparatorText("Guest Paravirt Graphics (Zero-Copy)");
            ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.45f, 1.0f),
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
                ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.25f, 1.0f),
                                   "Mode: AIM LOCKED (F1 to unlock | F2 hide HUD)");
            } else {
                ImGui::Text("Mode: UI Cursor (F1 Aim Lock | F2 HUD | RMB/Esc Back)");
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
            ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.45f, 1.0f),
                               "Status: VERIFIED (%s)", state.interop.device_name.c_str());
            ImGui::TextWrapped("%s", state.interop.diagnostic.c_str());
        } else {
            ImGui::TextColored(ImVec4(0.95f, 0.65f, 0.25f, 1.0f),
                               "Status: Fallback to ANGLE D3D11");
            ImGui::TextWrapped("%s", state.interop.diagnostic.c_str());
        }
        }
        ImGui::End();
    }

    // MuMuPlayer-style docked Android Navigation & Emulator Control Toolbar (right edge).
    // Automatically hides while in AIM_LOCKED FPS mode so it never blocks camera movement.
    if (state.input.active && state.toolbar_visible && !state.input.aim_locked) {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const float bar_w = state.toolbar_collapsed ? 26.0f : 62.0f;
        const float bar_h = state.toolbar_collapsed ? 42.0f : 318.0f;
        const float pos_x = vp->WorkPos.x + vp->WorkSize.x - bar_w - 6.0f;
        const float pos_y = vp->WorkPos.y + (vp->WorkSize.y - bar_h) * 0.5f;

        ImGui::SetNextWindowPos(ImVec2(pos_x, pos_y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(bar_w, bar_h), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.84f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f, 6.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 5.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);

        constexpr ImGuiWindowFlags kBarFlags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
        if (ImGui::Begin("##QivAndroidToolbar", nullptr, kBarFlags)) {
            if (state.toolbar_collapsed) {
                if (ImGui::Button("<", ImVec2(18.0f, 30.0f))) {
                    state.toolbar_collapsed = false;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Show Android buttons");
                }
            } else {
                const ImVec2 btn_sz(54.0f, 28.0f);
                if (ImGui::Button("Home", btn_sz)) {
                    state.pending_nav_action = HudNavAction::Home;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Android Home (Home)"); }

                if (ImGui::Button("Back", btn_sz)) {
                    state.pending_nav_action = HudNavAction::Back;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Android Back (Esc / Right-Click)"); }

                if (ImGui::Button("Apps", btn_sz)) {
                    state.pending_nav_action = HudNavAction::Recents;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Recent Apps / Overview"); }

                ImGui::Separator();

                if (ImGui::Button("Vol+", btn_sz)) {
                    state.pending_nav_action = HudNavAction::VolumeUp;
                }
                if (ImGui::Button("Vol-", btn_sz)) {
                    state.pending_nav_action = HudNavAction::VolumeDown;
                }
                if (ImGui::Button("Wake", btn_sz)) {
                    state.pending_nav_action = HudNavAction::Power;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Power / Wake Screen"); }

                ImGui::Separator();

                if (ImGui::Button("Aim", btn_sz)) {
                    state.pending_nav_action = HudNavAction::ToggleAimLock;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Toggle FPS Aim Lock (F1)"); }

                if (ImGui::Button(state.visible ? "HUD-" : "HUD+", btn_sz)) {
                    state.pending_nav_action = HudNavAction::ToggleHud;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Toggle Telemetry Overlay (F2)"); }

                if (ImGui::Button(">", ImVec2(54.0f, 20.0f))) {
                    state.toolbar_collapsed = true;
                }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Collapse Toolbar"); }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar(3);
    }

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
}

} // namespace qiv::shell
