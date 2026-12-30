// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gfx/color_buffer_token.hpp"

#include <Windows.h>

#include <cstdint>

namespace qiv::gfx {

enum class ColorBufferAuthResult : int32_t {
    Ok = 0,
    NotFound = -2,
    AccessDenied = -13,
};

// Decouples Phase 7B.5 hardware video decode/encode (MfD3D11VideoBackend in qivplayer.exe)
// from AngleBackend internals so DXGI NT-handle surfaces cross the qiv_gpu_worker.exe
// process boundary zero-copy via IPC (Phase 7B.6A).
class IVideoColorBufferImporter {
public:
    virtual ~IVideoColorBufferImporter() = default;

    [[nodiscard]] virtual bool get_adapter_luid(LUID& out_luid) const noexcept = 0;

    [[nodiscard]] virtual ColorBufferAuthResult authorize_color_buffer(
        uint32_t color_buffer,
        const ColorBufferToken& token) const noexcept = 0;

    [[nodiscard]] virtual ColorBufferAuthResult copy_video_shared_to_color_buffer(
        uint32_t color_buffer,
        const ColorBufferToken& token,
        HANDLE shared_nt_handle,
        uint32_t src_w,
        uint32_t src_h) noexcept = 0;

    [[nodiscard]] virtual ColorBufferAuthResult copy_color_buffer_to_video_shared(
        uint32_t color_buffer,
        const ColorBufferToken& token,
        HANDLE dst_shared_nt_handle,
        uint32_t& out_w,
        uint32_t& out_h) noexcept = 0;

    virtual void evict_video_shared_handle(HANDLE shared_nt_handle) noexcept = 0;
};

} // namespace qiv::gfx
