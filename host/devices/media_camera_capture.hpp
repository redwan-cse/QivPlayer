// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace qiv::devices {

inline constexpr uint64_t kMaxCameraImageBytes = 32ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kMaxCameraImageDim = 8192u;
inline constexpr uint64_t kMaxCameraVideoBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;

struct LetterboxRect {
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
};

struct NormalizedVideoFormat {
    uint32_t width = 0u;
    uint32_t height = 0u;
    int32_t stride = 0;
};

// Validates Media Foundation frame dimensions & stride on open() or CURRENTMEDIATYPECHANGED.
// Enforces [2, kMaxCameraImageDim], recomputes default stride when absent/zero, rejects negative
// NV12 strides (NV12 scaler is top-down only), and validates stride bounds.
[[nodiscard]] bool normalize_mf_video_format(
    bool is_nv12,
    uint32_t raw_w,
    uint32_t raw_h,
    uint32_t raw_stride,
    bool has_stride,
    NormalizedVideoFormat& out) noexcept;

// Computes a centered aspect-preserving fit-inside rectangle (even-aligned for NV12 chroma)
// so 1:1 QR codes and portrait photos never lose finder patterns or edges inside 16:9 frames.
[[nodiscard]] LetterboxRect compute_letterbox_fit_rect(
    uint32_t src_w,
    uint32_t src_h,
    uint32_t dst_w,
    uint32_t dst_h) noexcept;

// Converts a BGRA32 image to BT.601 JFIF full-range NV12 using centered letterbox framing
// with a clean neutral border (default border_luma=240 for high-contrast QR code readability).
void convert_bgra32_to_nv12_letterbox(
    const uint8_t* bgra,
    uint32_t bgra_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride,
    uint8_t border_luma = 240u,
    bool flip_vertical = false) noexcept;

// On-demand static image / QR code virtual camera session backed by Windows WIC.
// Decodes and converts once on open(); 0% CPU when closed.
class ImageCameraCaptureSession {
public:
    ImageCameraCaptureSession();
    ~ImageCameraCaptureSession();

    ImageCameraCaptureSession(const ImageCameraCaptureSession&) = delete;
    ImageCameraCaptureSession& operator=(const ImageCameraCaptureSession&) = delete;

    [[nodiscard]] bool open(std::string_view utf8_path, uint32_t dst_w, uint32_t dst_h) noexcept;
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;

    [[nodiscard]] bool copy_frame_nv12(
        uint8_t* dst_nv12,
        size_t dst_bytes,
        uint32_t& out_w,
        uint32_t& out_h) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// On-demand looping video-file virtual camera session backed by runtime-loaded Media Foundation.
// Immediately releases all IMFSourceReader / COM handles on close().
class VideoCameraCaptureSession {
public:
    VideoCameraCaptureSession();
    ~VideoCameraCaptureSession();

    VideoCameraCaptureSession(const VideoCameraCaptureSession&) = delete;
    VideoCameraCaptureSession& operator=(const VideoCameraCaptureSession&) = delete;

    [[nodiscard]] bool open(std::string_view utf8_path, uint32_t dst_w, uint32_t dst_h) noexcept;
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;

    [[nodiscard]] bool read_next_frame_nv12(
        uint8_t* dst_nv12,
        size_t dst_bytes,
        uint32_t& out_w,
        uint32_t& out_h,
        uint32_t& out_frame_ms,
        bool& fatal_error) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Deterministic host test fixture generators (WIC PNG & Media Foundation H.264 MP4).
[[nodiscard]] bool write_bgra32_png_for_test(
    std::string_view utf8_path,
    std::span<const uint8_t> bgra,
    uint32_t width,
    uint32_t height) noexcept;

[[nodiscard]] bool write_test_h264_mp4_for_test(
    std::string_view utf8_path,
    uint32_t width,
    uint32_t height,
    uint32_t frame_count) noexcept;

} // namespace qiv::devices
