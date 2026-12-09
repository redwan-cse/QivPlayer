// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if __has_include(<qiv/abi/qiv_camera_abi.h>)
#include <qiv/abi/qiv_camera_abi.h>
#else
#include "qiv_camera_abi.h"
#endif

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__linux__)
#include <fcntl.h>
#include <mutex>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace qiv::camera {

enum class RgbPixelLayout : int {
    RGB = 0,
    RGBA = 1,
    ARGB = 2,
};

inline uint8_t clamp_u8(int v) noexcept {
    if (v < 0) {
        return 0u;
    }
    if (v > 255) {
        return 255u;
    }
    return static_cast<uint8_t>(v);
}

inline bool validate_nv12_source(
    const uint8_t* src_nv12,
    size_t src_bytes,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t src_stride) noexcept {
    if (src_nv12 == nullptr || src_w < 2u || src_h < 2u || src_stride < src_w) {
        return false;
    }
    if (src_w > QIV_CAMERA_MAX_WIDTH || src_h > QIV_CAMERA_MAX_HEIGHT) {
        return false;
    }
    const size_t y_bytes = static_cast<size_t>(src_stride) * static_cast<size_t>(src_h);
    const size_t uv_rows = static_cast<size_t>(src_h) / 2u;
    const size_t uv_bytes = static_cast<size_t>(src_stride) * uv_rows;
    return src_bytes >= (y_bytes + uv_bytes);
}

inline void map_dst_to_src(
    uint32_t dx,
    uint32_t dy,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t src_w,
    uint32_t src_h,
    bool rotate_90,
    bool mirror_x,
    uint32_t& sx,
    uint32_t& sy) noexcept {
    const uint32_t eff_x = mirror_x ? (dst_w - 1u - dx) : dx;
    if (rotate_90) {
        // 90-degree clockwise mapping from landscape webcam into portrait sensor buffer.
        sx = static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_w) / dst_h);
        sy = static_cast<uint32_t>((static_cast<uint64_t>(dst_w - 1u - eff_x) * src_h) / dst_w);
    } else {
        sx = static_cast<uint32_t>((static_cast<uint64_t>(eff_x) * src_w) / dst_w);
        sy = static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_h) / dst_h);
    }
    if (sx >= src_w) {
        sx = src_w - 1u;
    }
    if (sy >= src_h) {
        sy = src_h - 1u;
    }
}

[[nodiscard]] inline bool scale_nv12_to_yuv420(
    const uint8_t* src_nv12,
    size_t src_bytes,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t src_stride,
    uint8_t* dst_y,
    uint8_t* dst_cb,
    uint8_t* dst_cr,
    uint32_t y_stride,
    uint32_t cbcr_stride,
    uint32_t cbcr_step,
    uint32_t dst_w,
    uint32_t dst_h,
    bool rotate_90,
    bool mirror_x) noexcept {
    if (!validate_nv12_source(src_nv12, src_bytes, src_w, src_h, src_stride)) {
        return false;
    }
    if (dst_y == nullptr || dst_cb == nullptr || dst_cr == nullptr ||
        dst_w == 0u || dst_h == 0u || cbcr_step == 0u) {
        return false;
    }
    if (y_stride < dst_w) {
        return false;
    }
    const uint32_t half_w = dst_w / 2u;
    const uint32_t half_h = dst_h / 2u;
    if (half_w > 0u && cbcr_stride < static_cast<uint32_t>((half_w - 1u) * cbcr_step + 1u)) {
        return false;
    }

    const uint8_t* src_y = src_nv12;
    const uint8_t* src_uv = src_nv12 + static_cast<size_t>(src_stride) * static_cast<size_t>(src_h);

    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        uint8_t* row_y = dst_y + static_cast<size_t>(dy) * static_cast<size_t>(y_stride);
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            uint32_t sx = 0u;
            uint32_t sy = 0u;
            map_dst_to_src(dx, dy, dst_w, dst_h, src_w, src_h, rotate_90, mirror_x, sx, sy);
            row_y[dx] = src_y[static_cast<size_t>(sy) * static_cast<size_t>(src_stride) + sx];
        }
    }

    const uint32_t src_uv_h = src_h / 2u;
    const uint32_t src_uv_w = src_w / 2u;
    for (uint32_t cy = 0u; cy < half_h; ++cy) {
        uint8_t* row_cb = dst_cb + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
        uint8_t* row_cr = dst_cr + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
        const uint32_t dy = cy * 2u;
        for (uint32_t cx = 0u; cx < half_w; ++cx) {
            const uint32_t dx = cx * 2u;
            uint32_t sx = 0u;
            uint32_t sy = 0u;
            map_dst_to_src(dx, dy, dst_w, dst_h, src_w, src_h, rotate_90, mirror_x, sx, sy);
            const uint32_t sux = std::min(sx / 2u, src_uv_w - 1u);
            const uint32_t suy = std::min(sy / 2u, src_uv_h - 1u);
            const size_t uv_off =
                static_cast<size_t>(suy) * static_cast<size_t>(src_stride) + static_cast<size_t>(sux) * 2u;
            const size_t dst_off = static_cast<size_t>(cx) * static_cast<size_t>(cbcr_step);
            row_cb[dst_off] = src_uv[uv_off];
            row_cr[dst_off] = src_uv[uv_off + 1u];
        }
    }
    return true;
}

[[nodiscard]] inline bool scale_nv12_to_rgb(
    const uint8_t* src_nv12,
    size_t src_bytes,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t src_stride,
    uint8_t* dst_rgb,
    uint32_t dst_stride,
    uint32_t dst_w,
    uint32_t dst_h,
    RgbPixelLayout layout,
    bool mirror_x) noexcept {
    if (!validate_nv12_source(src_nv12, src_bytes, src_w, src_h, src_stride)) {
        return false;
    }
    if (dst_rgb == nullptr || dst_w == 0u || dst_h == 0u) {
        return false;
    }
    const uint32_t bpp = (layout == RgbPixelLayout::RGB) ? 3u : 4u;
    if (dst_stride < dst_w * bpp) {
        return false;
    }

    const uint8_t* src_y = src_nv12;
    const uint8_t* src_uv = src_nv12 + static_cast<size_t>(src_stride) * static_cast<size_t>(src_h);
    const uint32_t src_uv_h = src_h / 2u;
    const uint32_t src_uv_w = src_w / 2u;

    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        uint8_t* px = dst_rgb + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            uint32_t sx = 0u;
            uint32_t sy = 0u;
            map_dst_to_src(dx, dy, dst_w, dst_h, src_w, src_h, false, mirror_x, sx, sy);
            const int y_val = static_cast<int>(src_y[static_cast<size_t>(sy) * src_stride + sx]);
            const uint32_t sux = std::min(sx / 2u, src_uv_w - 1u);
            const uint32_t suy = std::min(sy / 2u, src_uv_h - 1u);
            const size_t uv_off =
                static_cast<size_t>(suy) * static_cast<size_t>(src_stride) + static_cast<size_t>(sux) * 2u;
            const int u = static_cast<int>(src_uv[uv_off]) - 128;
            const int v = static_cast<int>(src_uv[uv_off + 1u]) - 128;

            // Standard BT.601 studio-range YUV -> RGB conversion.
            const int c = y_val - 16;
            const uint8_t r = clamp_u8((298 * c + 409 * v + 128) >> 8);
            const uint8_t g = clamp_u8((298 * c - 100 * u - 208 * v + 128) >> 8);
            const uint8_t b = clamp_u8((298 * c + 516 * u + 128) >> 8);

            switch (layout) {
                case RgbPixelLayout::RGB:
                    *px++ = r;
                    *px++ = g;
                    *px++ = b;
                    break;
                case RgbPixelLayout::RGBA:
                    *px++ = r;
                    *px++ = g;
                    *px++ = b;
                    *px++ = 255u;
                    break;
                case RgbPixelLayout::ARGB:
                    *px++ = 255u;
                    *px++ = r;
                    *px++ = g;
                    *px++ = b;
                    break;
            }
        }
    }
    return true;
}

#if defined(__linux__)

class QivCameraClient {
public:
    QivCameraClient() = default;
    ~QivCameraClient() { stop(); }

    QivCameraClient(const QivCameraClient&) = delete;
    QivCameraClient& operator=(const QivCameraClient&) = delete;

    void start(uint32_t camera_id, uint32_t width, uint32_t height, uint32_t fps) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (fd_ < 0) {
            fd_ = ::open("/dev/qiv_camera", O_RDWR | O_CLOEXEC);
            if (fd_ < 0) {
                return;
            }
            void* mapped = ::mmap(
                nullptr, QIV_CAMERA_RING_TOTAL_SIZE, PROT_READ, MAP_SHARED, fd_, 0);
            if (mapped == MAP_FAILED) {
                ::close(fd_);
                fd_ = -1;
                return;
            }
            ring_base_ = static_cast<const uint8_t*>(mapped);
        }
        QivCameraStartParams params{};
        params.camera_id = camera_id;
        params.width = width;
        params.height = height;
        params.fps = fps;
        (void)::ioctl(fd_, QIV_CAMERA_IOC_START, &params);
        started_ = true;
    }

    void stop() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (fd_ >= 0) {
            if (started_) {
                (void)::ioctl(fd_, QIV_CAMERA_IOC_STOP, 0);
                started_ = false;
            }
            if (ring_base_ != nullptr) {
                ::munmap(const_cast<uint8_t*>(ring_base_), QIV_CAMERA_RING_TOTAL_SIZE);
                ring_base_ = nullptr;
            }
            ::close(fd_);
            fd_ = -1;
        }
    }

    [[nodiscard]] bool try_fill_yuv420(
        uint8_t* dst_y,
        uint8_t* dst_cb,
        uint8_t* dst_cr,
        uint32_t y_stride,
        uint32_t cbcr_stride,
        uint32_t cbcr_step,
        uint32_t dst_w,
        uint32_t dst_h,
        bool rotate_90,
        bool mirror_x) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (fd_ < 0 || ring_base_ == nullptr || !started_) {
            return false;
        }
        for (int attempt = 0; attempt < 6; ++attempt) {
            QivCameraFrameInfo before{};
            if (::ioctl(fd_, QIV_CAMERA_IOC_GET_INFO, &before) != 0) {
                if (errno == EAGAIN || errno == EINTR) {
                    continue;
                }
                return false;
            }
            if ((before.frame_seq & 1u) != 0u) {
                continue;
            }
            if ((before.status_flags & QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE) != 0u ||
                (before.status_flags & QIV_CAMERA_STATUS_FRAME_READY) == 0u ||
                before.active_slot >= QIV_CAMERA_NUM_SLOTS ||
                before.format != QIV_CAMERA_FMT_NV12) {
                return false;
            }
            const uint8_t* slot_ptr =
                ring_base_ + static_cast<size_t>(before.active_slot) * QIV_CAMERA_SLOT_SIZE;
            if (!scale_nv12_to_yuv420(
                    slot_ptr, QIV_CAMERA_SLOT_SIZE,
                    before.width, before.height, before.stride,
                    dst_y, dst_cb, dst_cr, y_stride, cbcr_stride, cbcr_step,
                    dst_w, dst_h, rotate_90, mirror_x)) {
                return false;
            }
            QivCameraFrameInfo after{};
            if (::ioctl(fd_, QIV_CAMERA_IOC_GET_INFO, &after) == 0 &&
                after.frame_seq == before.frame_seq &&
                after.active_slot == before.active_slot) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool try_fill_rgb(
        uint8_t* dst_rgb,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_stride,
        RgbPixelLayout layout,
        bool mirror_x) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (fd_ < 0 || ring_base_ == nullptr || !started_) {
            return false;
        }
        for (int attempt = 0; attempt < 6; ++attempt) {
            QivCameraFrameInfo before{};
            if (::ioctl(fd_, QIV_CAMERA_IOC_GET_INFO, &before) != 0) {
                if (errno == EAGAIN || errno == EINTR) {
                    continue;
                }
                return false;
            }
            if ((before.frame_seq & 1u) != 0u) {
                continue;
            }
            if ((before.status_flags & QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE) != 0u ||
                (before.status_flags & QIV_CAMERA_STATUS_FRAME_READY) == 0u ||
                before.active_slot >= QIV_CAMERA_NUM_SLOTS ||
                before.format != QIV_CAMERA_FMT_NV12) {
                return false;
            }
            const uint8_t* slot_ptr =
                ring_base_ + static_cast<size_t>(before.active_slot) * QIV_CAMERA_SLOT_SIZE;
            if (!scale_nv12_to_rgb(
                    slot_ptr, QIV_CAMERA_SLOT_SIZE,
                    before.width, before.height, before.stride,
                    dst_rgb, dst_stride, dst_w, dst_h, layout, mirror_x)) {
                return false;
            }
            QivCameraFrameInfo after{};
            if (::ioctl(fd_, QIV_CAMERA_IOC_GET_INFO, &after) == 0 &&
                after.frame_seq == before.frame_seq &&
                after.active_slot == before.active_slot) {
                return true;
            }
        }
        return false;
    }

private:
    std::mutex mu_;
    int fd_ = -1;
    const uint8_t* ring_base_ = nullptr;
    bool started_ = false;
};

#endif // defined(__linux__)

} // namespace qiv::camera
