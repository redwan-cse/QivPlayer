// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gfx/angle_backend.hpp"

#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <span>

namespace qiv::gpu_worker {

// Owns read-only DXGI shared present-ring textures opened from qiv_gpu_worker.exe on the
// UI D3D11 device, publishing zero-copy PublishedFrame snapshots to FramePresenter while
// strictly rejecting stale surface_gen or out-of-range slot notifications (Phase 7B.6A G4).
class DxgiFrameReceiver {
public:
    static constexpr size_t kRingSlots = 3u;

    explicit DxgiFrameReceiver(ID3D11Device* ui_device) noexcept;
    ~DxgiFrameReceiver();

    DxgiFrameReceiver(const DxgiFrameReceiver&) = delete;
    DxgiFrameReceiver& operator=(const DxgiFrameReceiver&) = delete;

    // Takes ownership of all 3 duplicated DXGI NT handles (always closes them before return),
    // opens read-only SRV + IDXGIKeyedMutex per slot, and atomically advances surface_gen.
    [[nodiscard]] bool adopt_present_ring(
        uint32_t surface_gen,
        uint32_t width,
        uint32_t height,
        std::span<const HANDLE, kRingSlots> owned_nt_handles) noexcept;

    // Publishes slot_idx to presenter iff surface_gen matches current_gen_ and slot_idx < 3.
    [[nodiscard]] bool on_frame_ready(
        uint32_t surface_gen,
        uint32_t slot_idx,
        uint64_t frame_seq,
        uint32_t width,
        uint32_t height,
        bool y_inverted,
        qiv::gfx::FramePresenter& presenter) noexcept;

    [[nodiscard]] uint32_t current_generation() const noexcept;
    void reset() noexcept;

private:
    struct RingSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
    };

    Microsoft::WRL::ComPtr<ID3D11Device1> ui_device_;
    mutable std::mutex mutex_;
    uint32_t current_gen_ = 0u;
    uint32_t ring_width_ = 0u;
    uint32_t ring_height_ = 0u;
    std::array<RingSlot, kRingSlots> slots_{};
};

} // namespace qiv::gpu_worker
