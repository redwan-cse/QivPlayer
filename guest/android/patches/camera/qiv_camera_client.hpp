// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if __has_include(<qiv/abi/qiv_camera_abi.h>)
#include <qiv/abi/qiv_camera_abi.h>
#else
#include "qiv_camera_abi.h"
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__linux__)
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <new>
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

struct AspectCropRect {
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
};

// Compute centered aspect-ratio-preserving crop inside (src_w, src_h) for target aspect (eff_w, eff_h).
inline AspectCropRect compute_center_crop(
    uint32_t src_w,
    uint32_t src_h,
    uint32_t eff_w,
    uint32_t eff_h) noexcept {
    AspectCropRect r{0u, 0u, src_w, src_h};
    if (src_w < 2u || src_h < 2u || eff_w == 0u || eff_h == 0u) {
        return r;
    }
    const uint64_t lhs = static_cast<uint64_t>(src_w) * static_cast<uint64_t>(eff_h);
    const uint64_t rhs = static_cast<uint64_t>(src_h) * static_cast<uint64_t>(eff_w);
    if (lhs > rhs) {
        const uint32_t cw = std::clamp(
            static_cast<uint32_t>(rhs / static_cast<uint64_t>(eff_h)), 2u, src_w);
        r.w = cw;
        r.x0 = (src_w - cw) / 2u;
    } else if (lhs < rhs) {
        const uint32_t ch = std::clamp(
            static_cast<uint32_t>(lhs / static_cast<uint64_t>(eff_w)), 2u, src_h);
        r.h = ch;
        r.y0 = (src_h - ch) / 2u;
    }
    return r;
}

// Compute centered aspect-ratio-preserving crop inside (src_w, src_h) for target aspect (eff_w, eff_h)
// with optional digital zoom_ratio clamped safely to [1.0, 8.0].
inline AspectCropRect compute_center_crop_zoomed(
    uint32_t src_w,
    uint32_t src_h,
    uint32_t eff_w,
    uint32_t eff_h,
    float zoom_ratio) noexcept {
    AspectCropRect r = compute_center_crop(src_w, src_h, eff_w, eff_h);
    if (!std::isfinite(zoom_ratio) || zoom_ratio <= 1.0f || r.w < 4u || r.h < 4u) {
        return r;
    }
    const double z = std::clamp(static_cast<double>(zoom_ratio), 1.0, 8.0);
    const uint32_t zw = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(r.w) / z)), 2u, r.w);
    const uint32_t zh = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(r.h) / z)), 2u, r.h);
    r.x0 += (r.w - zw) / 2u;
    r.y0 += (r.h - zh) / 2u;
    r.w = zw;
    r.h = zh;
    return r;
}

inline int compute_sensor_prerotation_deg(
    uint32_t sensor_orientation,
    bool rotate_and_crop,
    bool is_front_facing = false) noexcept {
    // Camera2 rotates the sensor buffer clockwise by sensor_orientation (90 for back, 270 for front).
    // Counter-rotate incoming upright landscape frames by (360 - sensor_orientation) % 360 so both
    // viewfinder previews and saved JPEGs stay upright in portrait and landscape modes.
    // Under SCALER_ROTATE_AND_CROP_90 (landscape app on portrait sensor), back (270 -> +90 = 0)
    // and front (90 -> +270 = 0) both cancel sensor mounting cleanly without flipping upside down.
    int deg = (360 - static_cast<int>(sensor_orientation % 360u)) % 360;
    if (rotate_and_crop) {
        deg = (deg + (is_front_facing ? 270 : 90)) % 360;
    }
    return ((deg % 360) / 90) * 90;
}

inline void map_dst_to_src_cropped(
    uint32_t dx,
    uint32_t dy,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t src_w,
    uint32_t src_h,
    const AspectCropRect& crop,
    int rotation_deg,
    bool mirror_x,
    uint32_t& sx,
    uint32_t& sy) noexcept {
    const uint32_t eff_x = mirror_x ? (dst_w - 1u - dx) : dx;
    const int rot = ((rotation_deg % 360) + 360) % 360;
    if (rot == 90) {
        // 90-degree CW pre-rotation (front camera orientation=270).
        sx = crop.x0 + static_cast<uint32_t>((static_cast<uint64_t>(dy) * crop.w) / dst_h);
        sy = crop.y0 + static_cast<uint32_t>((static_cast<uint64_t>(dst_w - 1u - eff_x) * crop.h) / dst_w);
    } else if (rot == 180) {
        sx = crop.x0 + static_cast<uint32_t>((static_cast<uint64_t>(dst_w - 1u - eff_x) * crop.w) / dst_w);
        sy = crop.y0 + static_cast<uint32_t>((static_cast<uint64_t>(dst_h - 1u - dy) * crop.h) / dst_h);
    } else if (rot == 270) {
        // 270-degree CW (90-degree CCW) pre-rotation (back camera orientation=90).
        sx = crop.x0 + static_cast<uint32_t>((static_cast<uint64_t>(dst_h - 1u - dy) * crop.w) / dst_h);
        sy = crop.y0 + static_cast<uint32_t>((static_cast<uint64_t>(eff_x) * crop.h) / dst_w);
    } else {
        sx = crop.x0 + static_cast<uint32_t>((static_cast<uint64_t>(eff_x) * crop.w) / dst_w);
        sy = crop.y0 + static_cast<uint32_t>((static_cast<uint64_t>(dy) * crop.h) / dst_h);
    }
    if (sx >= src_w) {
        sx = src_w - 1u;
    }
    if (sy >= src_h) {
        sy = src_h - 1u;
    }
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
    const int rot = rotate_90 ? 90 : 0;
    const AspectCropRect crop = compute_center_crop(
        src_w, src_h, rotate_90 ? dst_h : dst_w, rotate_90 ? dst_w : dst_h);
    map_dst_to_src_cropped(dx, dy, dst_w, dst_h, src_w, src_h, crop, rot, mirror_x, sx, sy);
}

// 3-slot round-robin ring (QIV_CAMERA_NUM_SLOTS == 3):
// before_seq is even (2k) pointing at active slot S. Host writes (S+1)%3 before bumping seq
// to 2k+1..2k+2, then writes (S+2)%3 before 2k+3..2k+4. Slot S cannot be overwritten until
// after seq reaches 2k+4, so unsigned delta <= 2 guarantees slot S stayed completely untouched.
inline bool is_triple_buffer_read_consistent(uint32_t before_seq, uint32_t after_seq) noexcept {
    return (before_seq & 1u) == 0u &&
           static_cast<uint32_t>(after_seq - before_seq) <= 2u;
}

[[nodiscard]] inline bool scale_nv12_to_yuv420_rot(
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
    int rotation_deg,
    bool mirror_x,
    float zoom_ratio = 1.0f) noexcept {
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
    if (half_w > 0u &&
        static_cast<uint64_t>(cbcr_stride) <
            static_cast<uint64_t>(half_w - 1u) * static_cast<uint64_t>(cbcr_step) + 1ULL) {
        return false;
    }

    const int rot = ((rotation_deg % 360) + 360) % 360;
    const bool swapped_axes = (rot == 90 || rot == 270);
    const uint8_t* src_y = src_nv12;
    const uint8_t* src_uv = src_nv12 + static_cast<size_t>(src_stride) * static_cast<size_t>(src_h);
    const AspectCropRect crop = compute_center_crop_zoomed(
        src_w, src_h, swapped_axes ? dst_h : dst_w, swapped_axes ? dst_w : dst_h, zoom_ratio);
    const uint32_t src_uv_h = src_h / 2u;
    const uint32_t src_uv_w = src_w / 2u;

    constexpr uint32_t kLutCap = 4096u;
    if (dst_w <= kLutCap) {
        uint32_t x_lut[kLutCap];
        if (!swapped_axes) {
            const bool flip_x = (rot == 180) ? !mirror_x : mirror_x;
            const bool flip_y = (rot == 180);
            for (uint32_t dx = 0u; dx < dst_w; ++dx) {
                const uint32_t eff_x = flip_x ? (dst_w - 1u - dx) : dx;
                const uint32_t sx = crop.x0 + static_cast<uint32_t>(
                    (static_cast<uint64_t>(eff_x) * crop.w) / dst_w);
                x_lut[dx] = (sx < src_w) ? sx : (src_w - 1u);
            }
            const bool direct_row_copy =
                !flip_x && crop.x0 == 0u && crop.w == dst_w && dst_w <= src_w;
            for (uint32_t dy = 0u; dy < dst_h; ++dy) {
                const uint32_t eff_y = flip_y ? (dst_h - 1u - dy) : dy;
                uint32_t sy = crop.y0 + static_cast<uint32_t>(
                    (static_cast<uint64_t>(eff_y) * crop.h) / dst_h);
                if (sy >= src_h) {
                    sy = src_h - 1u;
                }
                const uint8_t* src_y_row = src_y + static_cast<size_t>(sy) * static_cast<size_t>(src_stride);
                uint8_t* row_y = dst_y + static_cast<size_t>(dy) * static_cast<size_t>(y_stride);
                if (direct_row_copy) {
                    std::memcpy(row_y, src_y_row, dst_w);
                } else {
                    for (uint32_t dx = 0u; dx < dst_w; ++dx) {
                        row_y[dx] = src_y_row[x_lut[dx]];
                    }
                }
            }

            uint32_t uv_off_lut[kLutCap / 2u];
            for (uint32_t cx = 0u; cx < half_w; ++cx) {
                const uint32_t sux = std::min(x_lut[cx * 2u] / 2u, src_uv_w - 1u);
                uv_off_lut[cx] = sux * 2u;
            }
            for (uint32_t cy = 0u; cy < half_h; ++cy) {
                const uint32_t dy = cy * 2u;
                const uint32_t eff_y = flip_y ? (dst_h - 1u - dy) : dy;
                uint32_t sy = crop.y0 + static_cast<uint32_t>(
                    (static_cast<uint64_t>(eff_y) * crop.h) / dst_h);
                if (sy >= src_h) {
                    sy = src_h - 1u;
                }
                const uint32_t suy = std::min(sy / 2u, src_uv_h - 1u);
                const uint8_t* src_uv_row =
                    src_uv + static_cast<size_t>(suy) * static_cast<size_t>(src_stride);
                uint8_t* row_cb = dst_cb + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
                uint8_t* row_cr = dst_cr + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
                if (cbcr_step == 1u) {
                    for (uint32_t cx = 0u; cx < half_w; ++cx) {
                        const uint32_t off = uv_off_lut[cx];
                        row_cb[cx] = src_uv_row[off];
                        row_cr[cx] = src_uv_row[off + 1u];
                    }
                } else {
                    for (uint32_t cx = 0u; cx < half_w; ++cx) {
                        const uint32_t off = uv_off_lut[cx];
                        const size_t dst_off = static_cast<size_t>(cx) * static_cast<size_t>(cbcr_step);
                        row_cb[dst_off] = src_uv_row[off];
                        row_cr[dst_off] = src_uv_row[off + 1u];
                    }
                }
            }
            return true;
        }

        // Rotated 90 deg CW (rot==90) or 90 deg CCW (rot==270): precompute source Y index for each dst X.
        const bool is_cw90 = (rot == 90);
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            const uint32_t eff_x = mirror_x ? (dst_w - 1u - dx) : dx;
            const uint32_t y_num = is_cw90 ? (dst_w - 1u - eff_x) : eff_x;
            const uint32_t sy = crop.y0 + static_cast<uint32_t>(
                (static_cast<uint64_t>(y_num) * crop.h) / dst_w);
            x_lut[dx] = (sy < src_h) ? sy : (src_h - 1u);
        }
        for (uint32_t dy = 0u; dy < dst_h; ++dy) {
            const uint32_t x_num = is_cw90 ? dy : (dst_h - 1u - dy);
            uint32_t sx = crop.x0 + static_cast<uint32_t>(
                (static_cast<uint64_t>(x_num) * crop.w) / dst_h);
            if (sx >= src_w) {
                sx = src_w - 1u;
            }
            uint8_t* row_y = dst_y + static_cast<size_t>(dy) * static_cast<size_t>(y_stride);
            for (uint32_t dx = 0u; dx < dst_w; ++dx) {
                row_y[dx] = src_y[static_cast<size_t>(x_lut[dx]) * static_cast<size_t>(src_stride) + sx];
            }
        }
        for (uint32_t cy = 0u; cy < half_h; ++cy) {
            const uint32_t dy = cy * 2u;
            const uint32_t x_num = is_cw90 ? dy : (dst_h - 1u - dy);
            uint32_t sx = crop.x0 + static_cast<uint32_t>(
                (static_cast<uint64_t>(x_num) * crop.w) / dst_h);
            if (sx >= src_w) {
                sx = src_w - 1u;
            }
            const uint32_t sux = std::min(sx / 2u, src_uv_w - 1u);
            const size_t sux_off = static_cast<size_t>(sux) * 2u;
            uint8_t* row_cb = dst_cb + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
            uint8_t* row_cr = dst_cr + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
            for (uint32_t cx = 0u; cx < half_w; ++cx) {
                const uint32_t suy = std::min(x_lut[cx * 2u] / 2u, src_uv_h - 1u);
                const size_t uv_off =
                    static_cast<size_t>(suy) * static_cast<size_t>(src_stride) + sux_off;
                const size_t dst_off = static_cast<size_t>(cx) * static_cast<size_t>(cbcr_step);
                row_cb[dst_off] = src_uv[uv_off];
                row_cr[dst_off] = src_uv[uv_off + 1u];
            }
        }
        return true;
    }

    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        uint8_t* row_y = dst_y + static_cast<size_t>(dy) * static_cast<size_t>(y_stride);
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            uint32_t sx = 0u;
            uint32_t sy = 0u;
            map_dst_to_src_cropped(dx, dy, dst_w, dst_h, src_w, src_h, crop, rot, mirror_x, sx, sy);
            row_y[dx] = src_y[static_cast<size_t>(sy) * static_cast<size_t>(src_stride) + sx];
        }
    }

    for (uint32_t cy = 0u; cy < half_h; ++cy) {
        uint8_t* row_cb = dst_cb + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
        uint8_t* row_cr = dst_cr + static_cast<size_t>(cy) * static_cast<size_t>(cbcr_stride);
        const uint32_t dy = cy * 2u;
        for (uint32_t cx = 0u; cx < half_w; ++cx) {
            const uint32_t dx = cx * 2u;
            uint32_t sx = 0u;
            uint32_t sy = 0u;
            map_dst_to_src_cropped(dx, dy, dst_w, dst_h, src_w, src_h, crop, rot, mirror_x, sx, sy);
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
    return scale_nv12_to_yuv420_rot(
        src_nv12, src_bytes, src_w, src_h, src_stride,
        dst_y, dst_cb, dst_cr, y_stride, cbcr_stride, cbcr_step,
        dst_w, dst_h, rotate_90 ? 90 : 0, mirror_x);
}

[[nodiscard]] inline bool scale_nv12_to_rgb_rot(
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
    int rotation_deg,
    bool mirror_x,
    float zoom_ratio = 1.0f) noexcept {
    if (!validate_nv12_source(src_nv12, src_bytes, src_w, src_h, src_stride)) {
        return false;
    }
    if (dst_rgb == nullptr || dst_w == 0u || dst_h == 0u) {
        return false;
    }
    const uint32_t bpp = (layout == RgbPixelLayout::RGB) ? 3u : 4u;
    if (static_cast<uint64_t>(dst_stride) <
        static_cast<uint64_t>(dst_w) * static_cast<uint64_t>(bpp)) {
        return false;
    }

    const int rot = ((rotation_deg % 360) + 360) % 360;
    const bool swapped_axes = (rot == 90 || rot == 270);
    const uint8_t* src_y = src_nv12;
    const uint8_t* src_uv = src_nv12 + static_cast<size_t>(src_stride) * static_cast<size_t>(src_h);
    const uint32_t src_uv_h = src_h / 2u;
    const uint32_t src_uv_w = src_w / 2u;
    const AspectCropRect crop = compute_center_crop_zoomed(
        src_w, src_h, swapped_axes ? dst_h : dst_w, swapped_axes ? dst_w : dst_h, zoom_ratio);

    constexpr uint32_t kLutCap = 4096u;
    uint32_t sx_lut[kLutCap];
    uint32_t uv_off_lut[kLutCap];
    const bool use_lut = (rot == 0 && dst_w <= kLutCap);
    if (use_lut) {
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            const uint32_t eff_x = mirror_x ? (dst_w - 1u - dx) : dx;
            const uint32_t sx = crop.x0 + static_cast<uint32_t>(
                (static_cast<uint64_t>(eff_x) * crop.w) / dst_w);
            const uint32_t clamped_sx = (sx < src_w) ? sx : (src_w - 1u);
            sx_lut[dx] = clamped_sx;
            uv_off_lut[dx] = std::min(clamped_sx / 2u, src_uv_w - 1u) * 2u;
        }
    }

    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        uint8_t* px = dst_rgb + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);
        if (use_lut) {
            uint32_t sy = crop.y0 + static_cast<uint32_t>(
                (static_cast<uint64_t>(dy) * crop.h) / dst_h);
            if (sy >= src_h) {
                sy = src_h - 1u;
            }
            const uint32_t suy = std::min(sy / 2u, src_uv_h - 1u);
            const uint8_t* src_y_row = src_y + static_cast<size_t>(sy) * static_cast<size_t>(src_stride);
            const uint8_t* src_uv_row = src_uv + static_cast<size_t>(suy) * static_cast<size_t>(src_stride);
            for (uint32_t dx = 0u; dx < dst_w; ++dx) {
                const int y_val = static_cast<int>(src_y_row[sx_lut[dx]]);
                const uint32_t uv_off = uv_off_lut[dx];
                const int u = static_cast<int>(src_uv_row[uv_off]) - 128;
                const int v = static_cast<int>(src_uv_row[uv_off + 1u]) - 128;
                const uint8_t r = clamp_u8(y_val + ((359 * v + 128) >> 8));
                const uint8_t g = clamp_u8(y_val - ((88 * u + 183 * v + 128) >> 8));
                const uint8_t b = clamp_u8(y_val + ((454 * u + 128) >> 8));
                switch (layout) {
                    case RgbPixelLayout::RGB:
                        *px++ = r; *px++ = g; *px++ = b;
                        break;
                    case RgbPixelLayout::RGBA:
                        *px++ = r; *px++ = g; *px++ = b; *px++ = 255u;
                        break;
                    case RgbPixelLayout::ARGB:
                        *px++ = 255u; *px++ = r; *px++ = g; *px++ = b;
                        break;
                }
            }
            continue;
        }
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            uint32_t sx = 0u;
            uint32_t sy = 0u;
            map_dst_to_src_cropped(dx, dy, dst_w, dst_h, src_w, src_h, crop, rot, mirror_x, sx, sy);
            const uint32_t sux = std::min(sx / 2u, src_uv_w - 1u);
            const uint32_t suy = std::min(sy / 2u, src_uv_h - 1u);
            const int y_val = static_cast<int>(
                src_y[static_cast<size_t>(sy) * static_cast<size_t>(src_stride) + sx]);
            const size_t uv_off =
                static_cast<size_t>(suy) * static_cast<size_t>(src_stride) + static_cast<size_t>(sux) * 2u;
            const int u = static_cast<int>(src_uv[uv_off]) - 128;
            const int v = static_cast<int>(src_uv[uv_off + 1u]) - 128;
            const uint8_t r = clamp_u8(y_val + ((359 * v + 128) >> 8));
            const uint8_t g = clamp_u8(y_val - ((88 * u + 183 * v + 128) >> 8));
            const uint8_t b = clamp_u8(y_val + ((454 * u + 128) >> 8));
            switch (layout) {
                case RgbPixelLayout::RGB:
                    *px++ = r; *px++ = g; *px++ = b;
                    break;
                case RgbPixelLayout::RGBA:
                    *px++ = r; *px++ = g; *px++ = b; *px++ = 255u;
                    break;
                case RgbPixelLayout::ARGB:
                    *px++ = 255u; *px++ = r; *px++ = g; *px++ = b;
                    break;
            }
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
    return scale_nv12_to_rgb_rot(
        src_nv12, src_bytes, src_w, src_h, src_stride,
        dst_rgb, dst_stride, dst_w, dst_h, layout, 0, mirror_x, 1.0f);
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
        cached_valid_ = false;
    }

    [[nodiscard]] bool try_fill_yuv420_rot(
        uint8_t* dst_y,
        uint8_t* dst_cb,
        uint8_t* dst_cr,
        uint32_t y_stride,
        uint32_t cbcr_stride,
        uint32_t cbcr_step,
        uint32_t dst_w,
        uint32_t dst_h,
        int rotation_deg,
        bool mirror_x,
        float zoom_ratio = 1.0f) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        QivCameraFrameInfo info{};
        if (!snapshot_locked(info)) {
            return false;
        }
        return scale_nv12_to_yuv420_rot(
            scratch_.get(), scratch_cap_,
            info.width, info.height, info.stride,
            dst_y, dst_cb, dst_cr, y_stride, cbcr_stride, cbcr_step,
            dst_w, dst_h, rotation_deg, mirror_x, zoom_ratio);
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
        return try_fill_yuv420_rot(
            dst_y, dst_cb, dst_cr, y_stride, cbcr_stride, cbcr_step,
            dst_w, dst_h, rotate_90 ? 90 : 0, mirror_x, 1.0f);
    }

    [[nodiscard]] bool try_fill_rgb_rot(
        uint8_t* dst_rgb,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_stride,
        RgbPixelLayout layout,
        int rotation_deg,
        bool mirror_x,
        float zoom_ratio = 1.0f) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        QivCameraFrameInfo info{};
        if (!snapshot_locked(info)) {
            return false;
        }
        return scale_nv12_to_rgb_rot(
            scratch_.get(), scratch_cap_,
            info.width, info.height, info.stride,
            dst_rgb, dst_stride, dst_w, dst_h, layout, rotation_deg, mirror_x, zoom_ratio);
    }

    [[nodiscard]] bool try_fill_rgb(
        uint8_t* dst_rgb,
        uint32_t dst_w,
        uint32_t dst_h,
        uint32_t dst_stride,
        RgbPixelLayout layout,
        bool mirror_x) noexcept {
        return try_fill_rgb_rot(dst_rgb, dst_w, dst_h, dst_stride, layout, 0, mirror_x, 1.0f);
    }

private:
    // Snapshot the active NV12 ring slot via a single sequential memcpy into cached guest RAM
    // inside the seqlock window, reusing the snapshot when ZSL + Preview request the same frame_seq.
    [[nodiscard]] bool snapshot_locked(QivCameraFrameInfo& out_info) noexcept {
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
                cached_valid_ = false;
                return false;
            }
            const uint8_t* slot_ptr =
                ring_base_ + static_cast<size_t>(before.active_slot) * QIV_CAMERA_SLOT_SIZE;
            if (!validate_nv12_source(
                    slot_ptr, QIV_CAMERA_SLOT_SIZE, before.width, before.height, before.stride)) {
                return false;
            }
            const size_t frame_bytes =
                static_cast<size_t>(before.stride) * static_cast<size_t>(before.height) +
                static_cast<size_t>(before.stride) * (static_cast<size_t>(before.height) / 2u);
            if (cached_valid_ &&
                cached_info_.frame_seq == before.frame_seq &&
                cached_info_.width == before.width &&
                cached_info_.height == before.height &&
                cached_info_.stride == before.stride &&
                scratch_ != nullptr &&
                scratch_cap_ >= frame_bytes) {
                out_info = cached_info_;
                return true;
            }
            if (scratch_cap_ < frame_bytes) {
                std::unique_ptr<uint8_t[]> fresh(new (std::nothrow) uint8_t[frame_bytes]);
                if (!fresh) {
                    return false;
                }
                scratch_ = std::move(fresh);
                scratch_cap_ = frame_bytes;
            }
            std::memcpy(scratch_.get(), slot_ptr, frame_bytes);
            QivCameraFrameInfo after{};
            if (::ioctl(fd_, QIV_CAMERA_IOC_GET_INFO, &after) == 0 &&
                is_triple_buffer_read_consistent(before.frame_seq, after.frame_seq)) {
                cached_info_ = before;
                cached_valid_ = true;
                out_info = before;
                return true;
            }
        }
        return false;
    }

    std::mutex mu_;
    int fd_ = -1;
    const uint8_t* ring_base_ = nullptr;
    bool started_ = false;
    bool cached_valid_ = false;
    QivCameraFrameInfo cached_info_{};
    std::unique_ptr<uint8_t[]> scratch_;
    size_t scratch_cap_ = 0u;
};

#endif // defined(__linux__)

} // namespace qiv::camera
