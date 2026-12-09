// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace qiv::devices {

// On-demand translucent draggable borderless screen-region virtual camera capture.
// Uses WDA_EXCLUDEFROMCAPTURE so the capture frame border never appears inside Android frames.
class ScreenCameraCaptureSession {
public:
    ScreenCameraCaptureSession();
    ~ScreenCameraCaptureSession();

    ScreenCameraCaptureSession(const ScreenCameraCaptureSession&) = delete;
    ScreenCameraCaptureSession& operator=(const ScreenCameraCaptureSession&) = delete;

    // Creates the draggable overlay frame on the calling thread and prepares GDI capture surface.
    [[nodiscard]] bool open(uint32_t width, uint32_t height) noexcept;

    // Destroys the overlay frame window and GDI capture resources immediately.
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;

    // Pumps overlay drag messages and captures the underlying screen region into NV12.
    [[nodiscard]] bool capture_frame_nv12(
        uint8_t* dst_nv12,
        size_t dst_capacity,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_stride) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace qiv::devices
