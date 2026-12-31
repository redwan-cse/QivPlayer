// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/d3d11_swapchain.hpp"

#include <d3d11_4.h>
#include <dwmapi.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <cstdio>
#include <string_view>
#include <utility>

namespace qiv::shell {

namespace {

std::string format_hr(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

char ascii_lower(wchar_t wc) noexcept {
    if (wc >= L'A' && wc <= L'Z') {
        return static_cast<char>(wc - L'A' + L'a');
    }
    if (wc >= 0 && wc <= 127) {
        return static_cast<char>(wc);
    }
    return '\0';
}

bool contains_ascii_ci(std::wstring_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0u; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0u; j < needle.size(); ++j) {
            const char hc = ascii_lower(haystack[i + j]);
            char nc = needle[j];
            if (nc >= 'A' && nc <= 'Z') {
                nc = static_cast<char>(nc - 'A' + 'a');
            }
            if (hc != nc) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

} // namespace

AutoGfxRecommendation classify_dxgi_adapter_for_auto(
    const AdapterInfo& adapter,
    bool low_ram_host) noexcept {
    constexpr uint64_t kGiB = 1ULL << 30;
    const std::wstring_view desc(adapter.description);

    if (adapter.is_software ||
        adapter.vendor_id == 0x1414u ||
        contains_ascii_ci(desc, "microsoft basic render") ||
        contains_ascii_ci(desc, "warp")) {
        return {AutoGfxTarget::Software, "Software (WARP / CPU)",
                "Software or Microsoft Basic Render adapter detected"};
    }

    if (low_ram_host) {
        return {AutoGfxTarget::Angle, "ANGLE D3D11",
                "Low-RAM host prefers ANGLE D3D11 to conserve system memory"};
    }

    if (adapter.vendor_id == 0x10DEu) {
        // NVIDIA: modern Pascal/Turing/Ampere/Ada/Blackwell -> Vulkan; legacy GT/pre-Pascal -> ANGLE.
        const bool legacy_nv =
            contains_ascii_ci(desc, "gt 4") || contains_ascii_ci(desc, "gt 5") ||
            contains_ascii_ci(desc, "gt 6") || contains_ascii_ci(desc, "gt 7") ||
            contains_ascii_ci(desc, "gt 1030") || contains_ascii_ci(desc, "gtx 4") ||
            contains_ascii_ci(desc, "gtx 5") || contains_ascii_ci(desc, "gtx 6") ||
            contains_ascii_ci(desc, "gtx 7") || contains_ascii_ci(desc, "gtx 8") ||
            contains_ascii_ci(desc, "gtx 9") || contains_ascii_ci(desc, "quadro k") ||
            contains_ascii_ci(desc, "quadro m") || contains_ascii_ci(desc, "nvs");
        const bool modern_nv =
            contains_ascii_ci(desc, "rtx") || contains_ascii_ci(desc, "gtx 10") ||
            contains_ascii_ci(desc, "gtx 16") || contains_ascii_ci(desc, "quadro p") ||
            contains_ascii_ci(desc, "quadro t") || contains_ascii_ci(desc, "tesla") ||
            contains_ascii_ci(desc, "mx3") || contains_ascii_ci(desc, "mx4") ||
            contains_ascii_ci(desc, "mx5");
        if (!legacy_nv && (modern_nv || adapter.dedicated_vram_bytes >= 3ULL * kGiB)) {
            return {AutoGfxTarget::Vulkan, "Native Vulkan 1.3",
                    "Modern NVIDIA GPU supports zero-copy Vulkan 1.3 interop"};
        }
        return {AutoGfxTarget::Angle, "ANGLE D3D11",
                "Legacy NVIDIA GPU uses ANGLE D3D11 for best stability"};
    }

    if (adapter.vendor_id == 0x1002u) {
        // AMD: RDNA2/3/3.5 APUs (660M/680M/740M/760M/780M/860M/880M/890M) & RDNA RX 5000/6000/7000/9000+ -> Vulkan.
        // Note: modern_dgpu matches only RDNA+ model prefixes (e.g. "rx 5500"/"rx 5700"), so Polaris
        // "rx 550"/"rx 570" and pre-RDNA Vega/R5/R7/R9/HD naturally fall through to ANGLE D3D11.
        const bool modern_apu =
            contains_ascii_ci(desc, "660m") || contains_ascii_ci(desc, "680m") ||
            contains_ascii_ci(desc, "740m") || contains_ascii_ci(desc, "760m") ||
            contains_ascii_ci(desc, "780m") || contains_ascii_ci(desc, "860m") ||
            contains_ascii_ci(desc, "880m") || contains_ascii_ci(desc, "890m") ||
            contains_ascii_ci(desc, "8050s") || contains_ascii_ci(desc, "8060s");
        const bool modern_dgpu =
            contains_ascii_ci(desc, "rx 5300") || contains_ascii_ci(desc, "rx 5500") ||
            contains_ascii_ci(desc, "rx 5600") || contains_ascii_ci(desc, "rx 5700") ||
            contains_ascii_ci(desc, "rx 6") || contains_ascii_ci(desc, "rx 7") ||
            contains_ascii_ci(desc, "rx 9") || contains_ascii_ci(desc, "pro w6") ||
            contains_ascii_ci(desc, "pro w7");
        if (modern_apu || (modern_dgpu && adapter.dedicated_vram_bytes >= 3ULL * kGiB)) {
            return {AutoGfxTarget::Vulkan, "Native Vulkan 1.3",
                    "Modern AMD RDNA GPU supports zero-copy Vulkan 1.3 interop"};
        }
        return {AutoGfxTarget::Angle, "ANGLE D3D11",
                "Pre-RDNA AMD GPU/APU uses ANGLE D3D11 for best compatibility"};
    }

    if (adapter.vendor_id == 0x8086u) {
        // Intel: Arc & Iris Xe (11th-gen+) -> Vulkan; UHD / HD / pre-Xe -> ANGLE.
        const bool modern_intel =
            contains_ascii_ci(desc, "arc") ||
            (contains_ascii_ci(desc, "xe") && !contains_ascii_ci(desc, "uhd"));
        if (modern_intel) {
            return {AutoGfxTarget::Vulkan, "Native Vulkan 1.3",
                    "Intel Arc / Iris Xe supports zero-copy Vulkan 1.3 interop"};
        }
        return {AutoGfxTarget::Angle, "ANGLE D3D11",
                "Intel UHD / legacy iGPU uses ANGLE D3D11 for best stability"};
    }

    if (adapter.dedicated_vram_bytes >= 4ULL * kGiB) {
        return {AutoGfxTarget::Vulkan, "Native Vulkan 1.3",
                "Dedicated GPU supports zero-copy Vulkan 1.3 interop"};
    }
    return {AutoGfxTarget::Angle, "ANGLE D3D11",
            "Defaulting to ANGLE D3D11 for broad driver compatibility"};
}

} // namespace qiv::shell

namespace qiv::gfx {

CrossVendorGpuPlan resolve_cross_vendor_gpu_plan(
    const qiv::shell::AdapterInfo& adapter,
    GfxBackendChoice requested,
    AngleSubBackend angle_override,
    bool low_ram_host,
    bool vulkan_interop_ok) noexcept {
    const auto rec = qiv::shell::classify_dxgi_adapter_for_auto(adapter, low_ram_host);
    const bool sw_adapter = adapter.is_software || (rec.target == qiv::shell::AutoGfxTarget::Software);
    const bool prefer_angle_auto = (rec.target != qiv::shell::AutoGfxTarget::Vulkan);
    const bool interop_ready = vulkan_interop_ok && !sw_adapter;

    CrossVendorGpuPlan plan{};
    plan.reason = rec.reason;

    if (requested == GfxBackendChoice::Software ||
        (requested == GfxBackendChoice::Auto && sw_adapter)) {
        plan.primary = GfxBackendChoice::Software;
        plan.enable_vulkan = false;
        plan.allow_angle_vulkan = false;
        plan.angle_mode = AngleSubBackend::D3D11;
        return plan;
    }

    plan.primary = resolve_gfx_backend_for_hardware(requested, prefer_angle_auto, interop_ready);
    plan.enable_vulkan = (plan.primary == GfxBackendChoice::Vulkan);

    if (angle_override == AngleSubBackend::D3D11) {
        plan.allow_angle_vulkan = false;
        plan.angle_mode = AngleSubBackend::D3D11;
        plan.reason = "Explicit ANGLE D3D11 override";
        return plan;
    }

    if (angle_override == AngleSubBackend::Vulkan) {
        if (interop_ready) {
            plan.allow_angle_vulkan = true;
            plan.angle_mode = AngleSubBackend::Vulkan;
            plan.reason = "Explicit ANGLE Vulkan override with verified DXGI interop";
        } else {
            plan.allow_angle_vulkan = false;
            plan.angle_mode = AngleSubBackend::D3D11;
            plan.reason = "ANGLE Vulkan requested but DXGI/Vulkan interop unavailable; falling back to ANGLE D3D11";
        }
        return plan;
    }

    // Explicit DirectX 11 (ANGLE ES 3.0) selection from Settings UI or `--gfx-backend angle`
    // without an explicit `--angle-backend vulkan` override must honor D3D11 rather than
    // silently upgrading to ANGLE Vulkan ES 3.2.
    if (requested == GfxBackendChoice::Angle) {
        plan.allow_angle_vulkan = false;
        plan.angle_mode = AngleSubBackend::D3D11;
        plan.reason = "Explicit DirectX 11 (ANGLE ES 3.0) selection";
        return plan;
    }

    // AngleSubBackend::Auto (with requested == Auto or Vulkan): allow ANGLE Vulkan (ES 3.2)
    // on interop-verified modern NVIDIA/AMD RDNA/Intel Arc & Iris Xe.
    if (!low_ram_host && interop_ready && rec.target == qiv::shell::AutoGfxTarget::Vulkan) {
        plan.allow_angle_vulkan = true;
        plan.angle_mode = AngleSubBackend::Auto;
    } else {
        plan.allow_angle_vulkan = false;
        plan.angle_mode = AngleSubBackend::D3D11;
    }
    return plan;
}

} // namespace qiv::gfx

namespace qiv::shell {

D3D11SwapChain::~D3D11SwapChain() {
    reset();
}

D3D11SwapChain::D3D11SwapChain(D3D11SwapChain&& other) noexcept
    : device_(std::move(other.device_)),
      context_(std::move(other.context_)),
      swapchain_(std::move(other.swapchain_)),
      rtv_(std::move(other.rtv_)),
      waitable_object_(std::exchange(other.waitable_object_, nullptr)),
      swapchain_flags_(std::exchange(other.swapchain_flags_, 0u)),
      width_(std::exchange(other.width_, 0u)),
      height_(std::exchange(other.height_, 0u)),
      tearing_supported_(std::exchange(other.tearing_supported_, false)),
      last_present_hr_(std::exchange(other.last_present_hr_, S_OK)),
      adapter_info_(std::move(other.adapter_info_)) {}

D3D11SwapChain& D3D11SwapChain::operator=(D3D11SwapChain&& other) noexcept {
    if (this != &other) {
        reset();
        device_ = std::move(other.device_);
        context_ = std::move(other.context_);
        swapchain_ = std::move(other.swapchain_);
        rtv_ = std::move(other.rtv_);
        waitable_object_ = std::exchange(other.waitable_object_, nullptr);
        swapchain_flags_ = std::exchange(other.swapchain_flags_, 0u);
        width_ = std::exchange(other.width_, 0u);
        height_ = std::exchange(other.height_, 0u);
        tearing_supported_ = std::exchange(other.tearing_supported_, false);
        last_present_hr_ = std::exchange(other.last_present_hr_, S_OK);
        adapter_info_ = std::move(other.adapter_info_);
    }
    return *this;
}

void D3D11SwapChain::reset() noexcept {
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->ClearState();
        context_->Flush();
    }
    rtv_.Reset();
    if (waitable_object_ != nullptr) {
        CloseHandle(waitable_object_);
        waitable_object_ = nullptr;
    }
    swapchain_.Reset();
    context_.Reset();
    device_.Reset();
}

bool D3D11SwapChain::create_render_target_view() noexcept {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> back_buffer;
    HRESULT hr = swapchain_->GetBuffer(0, IID_PPV_ARGS(&back_buffer));
    if (FAILED(hr)) {
        return false;
    }
    hr = device_->CreateRenderTargetView(back_buffer.Get(), nullptr, &rtv_);
    return SUCCEEDED(hr);
}

std::expected<D3D11SwapChain, std::string> D3D11SwapChain::create(
    HWND hwnd,
    uint32_t width,
    uint32_t height,
    bool enable_debug_layer,
    bool prefer_discrete_gpu,
    bool force_warp) {
    if (hwnd == nullptr || width == 0 || height == 0) {
        return std::unexpected("D3D11SwapChain::create: invalid HWND or zero dimensions");
    }

    D3D11SwapChain out;
    out.width_ = width;
    out.height_ = height;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    UINT create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (enable_debug_layer) {
        create_flags |= D3D11_CREATE_DEVICE_DEBUG;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> preferred_adapter;
    if (!force_warp && prefer_discrete_gpu) {
        Microsoft::WRL::ComPtr<IDXGIFactory6> factory6;
        if (SUCCEEDED(CreateDXGIFactory2(0u, IID_PPV_ARGS(&factory6)))) {
            for (UINT idx = 0u;; ++idx) {
                Microsoft::WRL::ComPtr<IDXGIAdapter1> cand;
                if (FAILED(factory6->EnumAdapterByGpuPreference(
                        idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&cand)))) {
                    break;
                }
                DXGI_ADAPTER_DESC1 desc1{};
                if (SUCCEEDED(cand->GetDesc1(&desc1)) &&
                    (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0u) {
                    preferred_adapter = std::move(cand);
                    break;
                }
            }
        }
    }

    D3D_FEATURE_LEVEL obtained_level = D3D_FEATURE_LEVEL_11_0;
    auto try_create_device = [&](IDXGIAdapter* explicit_adapter,
                                 D3D_DRIVER_TYPE explicit_driver_type,
                                 UINT flags) -> HRESULT {
        const D3D_DRIVER_TYPE driver_type =
            (explicit_adapter != nullptr) ? D3D_DRIVER_TYPE_UNKNOWN : explicit_driver_type;
        return D3D11CreateDevice(
            explicit_adapter,
            driver_type,
            nullptr,
            flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &out.device_,
            &obtained_level,
            &out.context_);
    };

    bool used_warp = false;
    HRESULT hr = E_FAIL;
    if (force_warp) {
        used_warp = true;
        hr = try_create_device(nullptr, D3D_DRIVER_TYPE_WARP, create_flags);
        if (FAILED(hr) && enable_debug_layer) {
            create_flags &= ~D3D11_CREATE_DEVICE_DEBUG;
            hr = try_create_device(nullptr, D3D_DRIVER_TYPE_WARP, create_flags);
        }
    } else {
        hr = try_create_device(preferred_adapter.Get(), D3D_DRIVER_TYPE_HARDWARE, create_flags);
        if (FAILED(hr) && enable_debug_layer) {
            // Fall back gracefully if Windows Graphics Tools debug layer is not installed.
            create_flags &= ~D3D11_CREATE_DEVICE_DEBUG;
            hr = try_create_device(preferred_adapter.Get(), D3D_DRIVER_TYPE_HARDWARE, create_flags);
        }
        if (FAILED(hr) && preferred_adapter != nullptr) {
            // Fall back cleanly to system default hardware adapter if explicit high-perf selection failed.
            hr = try_create_device(nullptr, D3D_DRIVER_TYPE_HARDWARE, create_flags);
        }
        if (FAILED(hr)) {
            // Final fallback: Microsoft WARP software rasterizer on GPU-less VMs / broken GPU drivers.
            used_warp = true;
            hr = try_create_device(nullptr, D3D_DRIVER_TYPE_WARP, create_flags);
        }
    }
    if (FAILED(hr)) {
        return std::unexpected(format_hr("D3D11CreateDevice", hr));
    }

    // Enable D3D11 multithread protection so ANGLE's RenderThread and the UI compositor
    // safely share this ID3D11Device without UMD race conditions.
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(out.device_.As(&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    hr = out.device_.As(&dxgi_device);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("QueryInterface(IDXGIDevice)", hr));
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("IDXGIDevice::GetAdapter", hr));
    }

    DXGI_ADAPTER_DESC adapter_desc{};
    hr = adapter->GetDesc(&adapter_desc);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("IDXGIAdapter::GetDesc", hr));
    }
    bool dxgi_software_flag = false;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
    if (SUCCEEDED(adapter.As(&adapter1))) {
        DXGI_ADAPTER_DESC1 desc1{};
        if (SUCCEEDED(adapter1->GetDesc1(&desc1))) {
            dxgi_software_flag = (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u;
        }
    }
    out.adapter_info_.description = adapter_desc.Description;
    out.adapter_info_.vendor_id = adapter_desc.VendorId;
    out.adapter_info_.device_id = adapter_desc.DeviceId;
    out.adapter_info_.luid = adapter_desc.AdapterLuid;
    out.adapter_info_.dedicated_vram_bytes = static_cast<uint64_t>(adapter_desc.DedicatedVideoMemory);
    out.adapter_info_.is_software =
        used_warp || dxgi_software_flag || (adapter_desc.VendorId == 0x1414u);
    LARGE_INTEGER umd_ver{};
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_ver))) {
        out.adapter_info_.driver_version = static_cast<uint64_t>(umd_ver.QuadPart);
    }

    Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
    hr = adapter->GetParent(IID_PPV_ARGS(&factory2));
    if (FAILED(hr)) {
        return std::unexpected(format_hr("IDXGIAdapter::GetParent(IDXGIFactory2)", hr));
    }

    Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory2.As(&factory5))) {
        BOOL allow_tearing = FALSE;
        if (SUCCEEDED(factory5->CheckFeatureSupport(
                DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing, sizeof(allow_tearing)))) {
            out.tearing_supported_ = (allow_tearing == TRUE);
        }
    }

    out.swapchain_flags_ = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (out.tearing_supported_) {
        out.swapchain_flags_ |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    DXGI_SWAP_CHAIN_DESC1 sc_desc{};
    sc_desc.Width = width;
    sc_desc.Height = height;
    sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc_desc.Stereo = FALSE;
    sc_desc.SampleDesc = {1, 0};
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = 2;
    sc_desc.Scaling = DXGI_SCALING_STRETCH;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sc_desc.Flags = out.swapchain_flags_;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
    hr = factory2->CreateSwapChainForHwnd(
        out.device_.Get(), hwnd, &sc_desc, nullptr, nullptr, &sc1);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("IDXGIFactory2::CreateSwapChainForHwnd", hr));
    }

    factory2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    hr = sc1.As(&out.swapchain_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("QueryInterface(IDXGISwapChain2)", hr));
    }

    hr = out.swapchain_->SetMaximumFrameLatency(1);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("IDXGISwapChain2::SetMaximumFrameLatency(1)", hr));
    }

    out.waitable_object_ = out.swapchain_->GetFrameLatencyWaitableObject();
    if (out.waitable_object_ == nullptr) {
        return std::unexpected("IDXGISwapChain2::GetFrameLatencyWaitableObject returned null");
    }

    if (!out.create_render_target_view()) {
        return std::unexpected("D3D11SwapChain::create: CreateRenderTargetView failed");
    }

    return out;
}

bool D3D11SwapChain::resize(uint32_t width, uint32_t height) {
    // Minimized or zero-area client rect: pause cleanly without calling ResizeBuffers(0, 0).
    if (width == 0 || height == 0) {
        return true;
    }
    if (!swapchain_ || !context_) {
        return false;
    }
    if (width == width_ && height == height_ && rtv_ != nullptr) {
        return true;
    }

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    rtv_.Reset();
    context_->Flush();

    const HRESULT hr = swapchain_->ResizeBuffers(
        0, width, height, DXGI_FORMAT_UNKNOWN, swapchain_flags_);
    if (FAILED(hr)) {
        return false;
    }

    width_ = width;
    height_ = height;
    return create_render_target_view();
}

bool D3D11SwapChain::wait_for_next_frame(uint32_t timeout_ms) noexcept {
    if (waitable_object_ == nullptr) {
        return false;
    }
    const DWORD wait_res = WaitForSingleObjectEx(waitable_object_, timeout_ms, TRUE);
    return wait_res == WAIT_OBJECT_0;
}

void D3D11SwapChain::begin_frame(const float clear_rgba[4]) noexcept {
    if (!context_ || !rtv_) {
        return;
    }
    ID3D11RenderTargetView* rtv = rtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(width_);
    vp.Height = static_cast<float>(height_);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);

    context_->ClearRenderTargetView(rtv, clear_rgba);
}

PresentStatus classify_present_hresult(HRESULT hr) noexcept {
    if (hr == DXGI_STATUS_OCCLUDED) {
        return PresentStatus::Occluded;
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return PresentStatus::DeviceLost;
    }
    return SUCCEEDED(hr) ? PresentStatus::Ok : PresentStatus::Error;
}

PresentStatus D3D11SwapChain::present(bool vsync, bool allow_tearing) noexcept {
    if (!swapchain_) {
        last_present_hr_ = E_POINTER;
        return PresentStatus::Error;
    }

    const UINT sync_interval = vsync ? 1u : 0u;
    const UINT flags = (!vsync && allow_tearing && tearing_supported_) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    last_present_hr_ = swapchain_->Present(sync_interval, flags);
    return classify_present_hresult(last_present_hr_);
}

namespace {

[[nodiscard]] uint64_t qpc_ticks_to_ns(uint64_t ticks, uint64_t freq) noexcept {
    if (freq == 0ULL) {
        return 0ULL;
    }
    constexpr uint64_t kNsPerSec = 1'000'000'000ULL;
    const uint64_t secs = ticks / freq;
    const uint64_t rem = ticks % freq;
    if (secs > UINT64_MAX / kNsPerSec) {
        return UINT64_MAX;
    }
    return secs * kNsPerSec + (rem * kNsPerSec) / freq;
}

using DwmGetCompositionTimingInfoFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);

DwmGetCompositionTimingInfoFn resolve_dwm_timing_fn() noexcept {
    static const DwmGetCompositionTimingInfoFn fn = []() noexcept -> DwmGetCompositionTimingInfoFn {
        HMODULE mod = GetModuleHandleW(L"dwmapi.dll");
        if (mod == nullptr) {
            mod = LoadLibraryW(L"dwmapi.dll");
        }
        if (mod == nullptr) {
            return nullptr;
        }
        const FARPROC proc = GetProcAddress(mod, "DwmGetCompositionTimingInfo");
        if (proc == nullptr) {
            return nullptr;
        }
        const auto raw = reinterpret_cast<uintptr_t>(proc);
        return reinterpret_cast<DwmGetCompositionTimingInfoFn>(raw);
    }();
    return fn;
}

} // namespace

HostVblankTiming D3D11SwapChain::query_vblank_timing(uint32_t fallback_hz) const noexcept {
    constexpr uint64_t kMinPeriodNs = 4'166'667ULL;   // 240 Hz
    constexpr uint64_t kMaxPeriodNs = 100'000'000ULL; // 10 Hz
    const uint32_t safe_hz =
        (fallback_hz < 10u) ? 60u : (fallback_hz > 240u ? 240u : fallback_hz);

    LARGE_INTEGER freq_li{};
    LARGE_INTEGER now_li{};
    (void)QueryPerformanceFrequency(&freq_li);
    (void)QueryPerformanceCounter(&now_li);
    const uint64_t freq = (freq_li.QuadPart > 0) ? static_cast<uint64_t>(freq_li.QuadPart) : 0ULL;
    const uint64_t now_ns = (now_li.QuadPart > 0)
                                ? qpc_ticks_to_ns(static_cast<uint64_t>(now_li.QuadPart), freq)
                                : 0ULL;

    HostVblankTiming out{};
    out.period_ns = 1'000'000'000ULL / static_cast<uint64_t>(safe_hz);
    out.qpc_ns = now_ns;
    out.phase_ns = (out.period_ns > 0ULL) ? (now_ns % out.period_ns) : 0ULL;
    out.from_dwm = false;

    if (freq == 0ULL) {
        return out;
    }

    if (const auto dwm_fn = resolve_dwm_timing_fn(); dwm_fn != nullptr) {
        DWM_TIMING_INFO info{};
        info.cbSize = sizeof(info);
        if (SUCCEEDED(dwm_fn(nullptr, &info)) && info.qpcRefreshPeriod > 0ULL) {
            const uint64_t dwm_period_ns = qpc_ticks_to_ns(info.qpcRefreshPeriod, freq);
            if (dwm_period_ns >= kMinPeriodNs && dwm_period_ns <= kMaxPeriodNs) {
                const uint64_t vblank_ns = qpc_ticks_to_ns(info.qpcVBlank, freq);
                out.period_ns = dwm_period_ns;
                out.phase_ns = vblank_ns % dwm_period_ns;
                out.from_dwm = true;
            }
        }
    }
    return out;
}

} // namespace qiv::shell
