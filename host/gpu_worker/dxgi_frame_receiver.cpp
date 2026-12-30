// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gpu_worker/dxgi_frame_receiver.hpp"

#include <utility>

namespace qiv::gpu_worker {

DxgiFrameReceiver::DxgiFrameReceiver(ID3D11Device* ui_device) noexcept {
    if (ui_device != nullptr) {
        (void)ui_device->QueryInterface(IID_PPV_ARGS(&ui_device_));
    }
}

DxgiFrameReceiver::~DxgiFrameReceiver() {
    reset();
}

bool DxgiFrameReceiver::adopt_present_ring(
    uint32_t surface_gen,
    uint32_t width,
    uint32_t height,
    std::span<const HANDLE, kRingSlots> owned_nt_handles) noexcept {
    // Always close caller-transferred NT handles on all return paths (zero handle leaks).
    struct HandleCloser {
        std::span<const HANDLE, kRingSlots> handles;
        ~HandleCloser() {
            for (HANDLE h : handles) {
                if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                    CloseHandle(h);
                }
            }
        }
    } closer{owned_nt_handles};

    if (!ui_device_ || surface_gen == 0u || width == 0u || height == 0u ||
        width > 16384u || height > 16384u) {
        return false;
    }

    std::array<RingSlot, kRingSlots> next_slots{};
    for (size_t i = 0; i < kRingSlots; ++i) {
        const HANDLE h = owned_nt_handles[i];
        if (h == nullptr || h == INVALID_HANDLE_VALUE) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        if (FAILED(ui_device_->OpenSharedResource1(h, IID_PPV_ARGS(&tex))) || !tex) {
            return false;
        }
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        const bool format_ok =
            td.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
            td.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        if (td.Width != width || td.Height != height ||
            !format_ok || (td.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0u) {
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km;
        if (FAILED(tex.As(&km)) || !km) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = td.Format;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1u;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(ui_device_->CreateShaderResourceView(tex.Get(), &srvd, &srv)) || !srv) {
            return false;
        }
        next_slots[i].texture = std::move(tex);
        next_slots[i].keyed_mutex = std::move(km);
        next_slots[i].srv = std::move(srv);
    }

    std::lock_guard lock(mutex_);
    if (surface_gen <= current_gen_) {
        return false;
    }
    slots_ = std::move(next_slots);
    current_gen_ = surface_gen;
    ring_width_ = width;
    ring_height_ = height;
    return true;
}

bool DxgiFrameReceiver::on_frame_ready(
    uint32_t surface_gen,
    uint32_t slot_idx,
    uint64_t frame_seq,
    uint32_t width,
    uint32_t height,
    bool y_inverted,
    qiv::gfx::FramePresenter& presenter) noexcept {
    if (surface_gen == 0u || slot_idx >= kRingSlots || width == 0u || height == 0u) {
        return false;
    }
    qiv::gfx::PublishedFrame frame{};
    {
        std::lock_guard lock(mutex_);
        if (surface_gen != current_gen_ || width != ring_width_ || height != ring_height_) {
            return false;
        }
        const auto& slot = slots_[slot_idx];
        if (!slot.srv || !slot.texture || !slot.keyed_mutex) {
            return false;
        }
        frame.srv = slot.srv;
        frame.texture = slot.texture;
        frame.keyed_mutex = slot.keyed_mutex;
        frame.width = width;
        frame.height = height;
        frame.frame_seq = frame_seq;
        frame.y_inverted = y_inverted;
    }
    presenter.publish(std::move(frame));
    return true;
}

uint32_t DxgiFrameReceiver::current_generation() const noexcept {
    std::lock_guard lock(mutex_);
    return current_gen_;
}

void DxgiFrameReceiver::reset() noexcept {
    std::lock_guard lock(mutex_);
    for (auto& s : slots_) {
        s.srv.Reset();
        s.keyed_mutex.Reset();
        s.texture.Reset();
    }
    current_gen_ = 0u;
    ring_width_ = 0u;
    ring_height_ = 0u;
}

} // namespace qiv::gpu_worker
