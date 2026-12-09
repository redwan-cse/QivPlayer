// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::devices {

struct WebcamDeviceInfo {
    std::string id;            // Stable 16-hex token derived from Windows symbolic link
    std::string friendly_name; // UTF-8 display name (e.g. "Logitech HD Webcam C920")
};

// Enumerates attached Windows video capture devices via runtime-loaded Media Foundation.
// Never throws or crashes if mfplat.dll is absent or 0 cameras are connected.
[[nodiscard]] std::vector<WebcamDeviceInfo> enumerate_host_webcams() noexcept;

// Converts a BGRA32 (top-down, or bottom-up when flip_vertical=true) image to BT.601 NV12 with scaling.
void convert_bgra32_to_nv12(
    const uint8_t* bgra,
    uint32_t bgra_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride,
    bool flip_vertical = false) noexcept;

// Converts a YUY2 (Y0-U-Y1-V packed 4:2:2) image to NV12 with scaling.
void convert_yuy2_to_nv12(
    const uint8_t* yuy2,
    uint32_t yuy2_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride) noexcept;

// Scales an NV12 image (Y plane followed by interleaved UV plane) into destination NV12 buffer.
void scale_nv12_to_nv12(
    const uint8_t* src_y,
    const uint8_t* src_uv,
    uint32_t src_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride) noexcept;

// On-demand Media Foundation webcam capture session (opened strictly while guest streams).
class WebcamCaptureSession {
public:
    WebcamCaptureSession();
    ~WebcamCaptureSession();

    WebcamCaptureSession(const WebcamCaptureSession&) = delete;
    WebcamCaptureSession& operator=(const WebcamCaptureSession&) = delete;

    // Opens the requested webcam token (or first available webcam if preferred_id is empty).
    // Returns false cleanly if mfplat.dll is missing, device is absent, or webcam is busy.
    [[nodiscard]] bool open(std::string_view preferred_id, uint32_t req_w, uint32_t req_h) noexcept;

    // Immediately shuts down IMFSourceReader/IMFMediaSource and releases hardware handles.
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;

    // Reads the next video frame and writes NV12 into dst_nv12 (dst_stride * dst_h * 3/2 bytes).
    // Returns true if a frame was produced; sets fatal_error=true on device disconnect/access loss.
    [[nodiscard]] bool read_frame_nv12(
        uint8_t* dst_nv12,
        size_t dst_capacity,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_stride,
        bool& fatal_error) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace qiv::devices
