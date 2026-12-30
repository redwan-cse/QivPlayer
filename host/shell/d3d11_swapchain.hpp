// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gfx/gfx_backend_choice.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <expected>
#include <string>

namespace qiv::shell {

struct AdapterInfo {
    std::wstring description;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    LUID luid{};
    uint64_t dedicated_vram_bytes = 0;
    uint64_t driver_version = 0;
    bool is_software = false;
};

enum class AutoGfxTarget : uint8_t {
    Vulkan = 0,
    Angle,
    Software,
};

struct AutoGfxRecommendation {
    AutoGfxTarget target = AutoGfxTarget::Angle;
    const char* target_label = "ANGLE D3D11";
    const char* reason = "";
};

[[nodiscard]] AutoGfxRecommendation classify_dxgi_adapter_for_auto(
    const AdapterInfo& adapter,
    bool low_ram_host = false) noexcept;

enum class PresentStatus {
    Ok,
    Occluded,
    DeviceLost,
    Error,
};

[[nodiscard]] PresentStatus classify_present_hresult(HRESULT hr) noexcept;

struct HostVblankTiming {
    uint64_t period_ns = 16'666'666ULL;
    uint64_t phase_ns = 0ULL;
    uint64_t qpc_ns = 0ULL;
    bool from_dwm = false;
};

class D3D11SwapChain {
public:
    D3D11SwapChain() = default;
    ~D3D11SwapChain();

    D3D11SwapChain(D3D11SwapChain&& other) noexcept;
    D3D11SwapChain& operator=(D3D11SwapChain&& other) noexcept;
    D3D11SwapChain(const D3D11SwapChain&) = delete;
    D3D11SwapChain& operator=(const D3D11SwapChain&) = delete;

    [[nodiscard]] static std::expected<D3D11SwapChain, std::string> create(
        HWND hwnd,
        uint32_t width,
        uint32_t height,
        bool enable_debug_layer,
        bool prefer_discrete_gpu = true,
        bool force_warp = false);

    [[nodiscard]] bool resize(uint32_t width, uint32_t height);
    [[nodiscard]] bool wait_for_next_frame(uint32_t timeout_ms = 1000) noexcept;
    void begin_frame(const float clear_rgba[4]) noexcept;
    [[nodiscard]] PresentStatus present(bool vsync, bool allow_tearing) noexcept;

    [[nodiscard]] ID3D11Device* device() const noexcept { return device_.Get(); }
    [[nodiscard]] ID3D11DeviceContext* context() const noexcept { return context_.Get(); }
    [[nodiscard]] IDXGISwapChain2* swapchain() const noexcept { return swapchain_.Get(); }
    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }
    [[nodiscard]] bool tearing_supported() const noexcept { return tearing_supported_; }
    [[nodiscard]] HRESULT last_present_hr() const noexcept { return last_present_hr_; }
    [[nodiscard]] const AdapterInfo& adapter_info() const noexcept { return adapter_info_; }
    [[nodiscard]] HostVblankTiming query_vblank_timing(uint32_t fallback_hz) const noexcept;

private:
    bool create_render_target_view() noexcept;
    void reset() noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapchain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;
    HANDLE waitable_object_ = nullptr;
    UINT swapchain_flags_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool tearing_supported_ = false;
    HRESULT last_present_hr_ = S_OK;
    AdapterInfo adapter_info_{};
};

} // namespace qiv::shell

namespace qiv::gfx {

[[nodiscard]] CrossVendorGpuPlan resolve_cross_vendor_gpu_plan(
    const qiv::shell::AdapterInfo& adapter,
    GfxBackendChoice requested,
    AngleSubBackend angle_override,
    bool low_ram_host,
    bool vulkan_interop_ok) noexcept;

} // namespace qiv::gfx
