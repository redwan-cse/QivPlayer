// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/d3d11_swapchain.hpp"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <utility>

namespace qiv::shell {

namespace {

std::string format_hr(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

} // namespace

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
    bool prefer_discrete_gpu) {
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
    if (prefer_discrete_gpu) {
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
    auto try_create_device = [&](IDXGIAdapter* explicit_adapter, UINT flags) -> HRESULT {
        const D3D_DRIVER_TYPE driver_type =
            (explicit_adapter != nullptr) ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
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

    HRESULT hr = try_create_device(preferred_adapter.Get(), create_flags);
    if (FAILED(hr) && enable_debug_layer) {
        // Fall back gracefully if Windows Graphics Tools debug layer is not installed.
        create_flags &= ~D3D11_CREATE_DEVICE_DEBUG;
        hr = try_create_device(preferred_adapter.Get(), create_flags);
    }
    if (FAILED(hr) && preferred_adapter != nullptr) {
        // Fall back cleanly to system default hardware adapter if explicit high-perf selection failed.
        hr = try_create_device(nullptr, create_flags);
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
    out.adapter_info_.description = adapter_desc.Description;
    out.adapter_info_.vendor_id = adapter_desc.VendorId;
    out.adapter_info_.device_id = adapter_desc.DeviceId;
    out.adapter_info_.luid = adapter_desc.AdapterLuid;
    out.adapter_info_.dedicated_vram_bytes = static_cast<uint64_t>(adapter_desc.DedicatedVideoMemory);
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

} // namespace qiv::shell
