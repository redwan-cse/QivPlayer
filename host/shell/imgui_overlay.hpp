// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"

#include <Windows.h>
#include <d3d11.h>

#include <cstdint>
#include <optional>
#include <string>

namespace qiv::shell {

struct HudInteropSummary {
    bool probed = false;
    bool ok = false;
    std::string device_name;
    uint32_t api_version = 0;
    std::string diagnostic;
};

struct HudGraphicsSummary {
    bool active = false;
    bool vulkan_active = false;
    std::string renderer_name;
    uint64_t guest_frames = 0;
    uint32_t active_contexts = 0;
    uint64_t cpu_readbacks = 0;
    uint64_t transcoded_textures = 0;
    uint64_t transcoded_vram_saved_bytes = 0;
    uint32_t frame_width = 0;
    uint32_t frame_height = 0;
};

struct HudMemorySummary {
    bool balloon_active = false;
    uint32_t total_slabs = 0;
    uint32_t committed_slabs = 0;
    uint32_t ballooned_slabs = 0;
    uint64_t guest_mem_total_kb = 0;
    uint64_t guest_mem_available_kb = 0;
    uint64_t guest_zram_used_kb = 0;
    bool auto_reclaim = false;
    bool request_reclaim_slabs = false;
};

struct HudInputSummary {
    bool active = false;
    bool aim_locked = false;
    uint32_t active_touches = 0;
    uint64_t events_pushed = 0;
    uint64_t events_dropped = 0;
};

enum class HudNavAction : uint8_t {
    None = 0,
    Back,
    Home,
    Recents,
    VolumeUp,
    VolumeDown,
    Power,
    ToggleAimLock,
    ToggleHud,
};

struct HudState {
    bool visible = true;
    bool toolbar_visible = true;
    bool toolbar_collapsed = false;
    HudNavAction pending_nav_action = HudNavAction::None;
    double fps = 0.0;
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    MemorySnapshot pre_d3d11_mem{};
    MemorySnapshot current_mem{};
    HardwareProfile hardware{};
    AdapterInfo adapter{};
    bool vsync = true;
    bool tearing_supported = false;
    HudInteropSummary interop{};
    HudGraphicsSummary gfx{};
    HudMemorySummary memory{};
    HudInputSummary input{};
    bool request_probe_interop = false;
};

class ImGuiOverlay {
public:
    ImGuiOverlay() = default;
    ~ImGuiOverlay();

    ImGuiOverlay(const ImGuiOverlay&) = delete;
    ImGuiOverlay& operator=(const ImGuiOverlay&) = delete;

    [[nodiscard]] bool init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context);
    [[nodiscard]] std::optional<LRESULT> wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    [[nodiscard]] bool wants_mouse() const noexcept;
    [[nodiscard]] bool wants_keyboard() const noexcept;
    void render(HudState& state);
    void shutdown() noexcept;

private:
    bool initialized_ = false;
};

} // namespace qiv::shell
