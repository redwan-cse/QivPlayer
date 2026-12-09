// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Pure C/C++ Gralloc5 YUV420 multi-plane layout math and fixed-point BT.709/BT.601 -> RGBA8888 converter.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Standard DRM FourCC codes for Android YUV420 video formats.
#define QIV_DRM_FORMAT_YUV420 0x32315559u /* 'YU12' (I420 / PixelFormat::YCBCR_420_888) */
#define QIV_DRM_FORMAT_YVU420 0x32315659u /* 'YV12' (PixelFormat::YV12) */
#define QIV_DRM_FORMAT_NV21   0x3132564Eu /* 'NV21' (PixelFormat::YCRCB_420_SP) */

typedef struct QivYuv420Layout {
    uint32_t y_stride;        // Bytes per luma row (16-byte aligned)
    uint32_t uv_stride;       // Bytes per chroma row (16-byte aligned)
    size_t y_offset;          // Byte offset of Y plane (always 0)
    size_t u_offset;          // Byte offset of Cb (U) plane (or first Cb byte in NV21)
    size_t v_offset;          // Byte offset of Cr (V) plane (or first Cr byte in NV21)
    uint32_t uv_pixel_stride; // 1 for planar YU12/YV12, 2 for semi-planar NV21
    size_t total_bytes;       // Total buffer allocation size in bytes
} QivYuv420Layout;

static inline bool qiv_is_yuv420_drm_format(uint32_t drm_fmt) {
    return drm_fmt == QIV_DRM_FORMAT_YUV420 ||
           drm_fmt == QIV_DRM_FORMAT_YVU420 ||
           drm_fmt == QIV_DRM_FORMAT_NV21;
}

static inline uint32_t qiv_align16_u32(uint32_t v) {
    return (v + 15u) & ~15u;
}

static inline QivYuv420Layout qiv_compute_yuv420_layout(uint32_t drm_fmt, uint32_t width, uint32_t height) {
    QivYuv420Layout lay;
    lay.y_stride = 0u;
    lay.uv_stride = 0u;
    lay.y_offset = 0u;
    lay.u_offset = 0u;
    lay.v_offset = 0u;
    lay.uv_pixel_stride = 0u;
    lay.total_bytes = 0u;

    if (!qiv_is_yuv420_drm_format(drm_fmt) || width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return lay;
    }

    const uint32_t y_stride = qiv_align16_u32(width);
    const uint32_t chroma_w = (width + 1u) / 2u;
    const uint32_t chroma_h = (height + 1u) / 2u;
    const size_t y_bytes = (size_t)y_stride * (size_t)height;

    lay.y_stride = y_stride;
    lay.y_offset = 0u;

    if (drm_fmt == QIV_DRM_FORMAT_NV21) {
        // Interleaved CrCb (V, U) chroma plane: 2 bytes per 2x2 chroma sample.
        const uint32_t uv_stride = qiv_align16_u32(chroma_w * 2u);
        const size_t uv_bytes = (size_t)uv_stride * (size_t)chroma_h;
        lay.uv_stride = uv_stride;
        lay.uv_pixel_stride = 2u;
        lay.v_offset = y_bytes;
        lay.u_offset = y_bytes + 1u;
        lay.total_bytes = y_bytes + uv_bytes;
    } else if (drm_fmt == QIV_DRM_FORMAT_YVU420) {
        // Android YV12: Y plane, then V (Cr) plane, then U (Cb) plane; both Y and UV strides 16-byte aligned.
        const uint32_t uv_stride = qiv_align16_u32(chroma_w);
        const size_t uv_bytes = (size_t)uv_stride * (size_t)chroma_h;
        lay.uv_stride = uv_stride;
        lay.uv_pixel_stride = 1u;
        lay.v_offset = y_bytes;
        lay.u_offset = y_bytes + uv_bytes;
        lay.total_bytes = y_bytes + uv_bytes * 2u;
    } else {
        // YU12 (I420 / YCbCr_420_888): Y plane, then U (Cb) plane, then V (Cr) plane.
        const uint32_t uv_stride = qiv_align16_u32(chroma_w);
        const size_t uv_bytes = (size_t)uv_stride * (size_t)chroma_h;
        lay.uv_stride = uv_stride;
        lay.uv_pixel_stride = 1u;
        lay.u_offset = y_bytes;
        lay.v_offset = y_bytes + uv_bytes;
        lay.total_bytes = y_bytes + uv_bytes * 2u;
    }
    return lay;
}

static inline uint8_t qiv_clamp_u8(int32_t v) {
    if (v <= 0) {
        return 0u;
    }
    if (v >= 255) {
        return 255u;
    }
    return (uint8_t)v;
}

static inline bool qiv_yuv420_rows_to_rgba8888(
    uint32_t drm_fmt,
    uint32_t width,
    uint32_t height,
    uint32_t y_start,
    uint32_t row_count,
    const uint8_t* src,
    size_t src_len,
    uint8_t* dst_rgba,
    size_t dst_len,
    bool bt709,
    bool full_range) {
    if (src == NULL || dst_rgba == NULL || width == 0u || height == 0u ||
        width > 8192u || height > 8192u || row_count == 0u ||
        y_start >= height || row_count > height - y_start) {
        return false;
    }
    const QivYuv420Layout lay = qiv_compute_yuv420_layout(drm_fmt, width, height);
    if (lay.total_bytes == 0u || src_len < lay.total_bytes) {
        return false;
    }
    const size_t required_dst = (size_t)width * (size_t)row_count * 4u;
    if (dst_len < required_dst) {
        return false;
    }

    // 10-bit fixed-point (scale = 1024) matrix coefficients for BT.709 / BT.601 (limited & full range).
    const int32_t y_bias = full_range ? 0 : 16;
    const int32_t c_y = full_range ? 1024 : 1192;
    int32_t c_rv = 1634;
    int32_t c_gu = -401;
    int32_t c_gv = -832;
    int32_t c_bu = 2066;
    if (bt709) {
        if (full_range) {
            c_rv = 1613;
            c_gu = -192;
            c_gv = -479;
            c_bu = 1900;
        } else {
            c_rv = 1836;
            c_gu = -218;
            c_gv = -546;
            c_bu = 2163;
        }
    } else if (full_range) {
        c_rv = 1436;
        c_gu = -352;
        c_gv = -731;
        c_bu = 1815;
    }

    const uint8_t* y_plane = src + lay.y_offset;
    const uint8_t* u_plane = src + lay.u_offset;
    const uint8_t* v_plane = src + lay.v_offset;
    const uint32_t uv_step = lay.uv_pixel_stride;

    for (uint32_t i = 0u; i < row_count; ++i) {
        const uint32_t row = y_start + i;
        const uint8_t* y_row = y_plane + (size_t)row * lay.y_stride;
        const size_t crow = (size_t)(row >> 1u);
        const uint8_t* u_row = u_plane + crow * lay.uv_stride;
        const uint8_t* v_row = v_plane + crow * lay.uv_stride;
        uint8_t* out_row = dst_rgba + (size_t)i * (size_t)width * 4u;

        uint32_t col = 0u;
        for (; col + 1u < width; col += 2u) {
            const size_t cidx = (size_t)(col >> 1u) * uv_step;
            const int32_t u = (int32_t)u_row[cidx] - 128;
            const int32_t v = (int32_t)v_row[cidx] - 128;
            const int32_t r_off = c_rv * v + 512;
            const int32_t g_off = c_gu * u + c_gv * v + 512;
            const int32_t b_off = c_bu * u + 512;

            const int32_t y0 = ((int32_t)y_row[col] - y_bias) * c_y;
            out_row[col * 4u + 0u] = qiv_clamp_u8((y0 + r_off) >> 10);
            out_row[col * 4u + 1u] = qiv_clamp_u8((y0 + g_off) >> 10);
            out_row[col * 4u + 2u] = qiv_clamp_u8((y0 + b_off) >> 10);
            out_row[col * 4u + 3u] = 255u;

            const int32_t y1 = ((int32_t)y_row[col + 1u] - y_bias) * c_y;
            out_row[(col + 1u) * 4u + 0u] = qiv_clamp_u8((y1 + r_off) >> 10);
            out_row[(col + 1u) * 4u + 1u] = qiv_clamp_u8((y1 + g_off) >> 10);
            out_row[(col + 1u) * 4u + 2u] = qiv_clamp_u8((y1 + b_off) >> 10);
            out_row[(col + 1u) * 4u + 3u] = 255u;
        }
        if (col < width) {
            const size_t cidx = (size_t)(col >> 1u) * uv_step;
            const int32_t u = (int32_t)u_row[cidx] - 128;
            const int32_t v = (int32_t)v_row[cidx] - 128;
            const int32_t y0 = ((int32_t)y_row[col] - y_bias) * c_y;
            out_row[col * 4u + 0u] = qiv_clamp_u8((y0 + c_rv * v + 512) >> 10);
            out_row[col * 4u + 1u] = qiv_clamp_u8((y0 + c_gu * u + c_gv * v + 512) >> 10);
            out_row[col * 4u + 2u] = qiv_clamp_u8((y0 + c_bu * u + 512) >> 10);
            out_row[col * 4u + 3u] = 255u;
        }
    }
    return true;
}

static inline bool qiv_yuv420_to_rgba8888(
    uint32_t drm_fmt,
    uint32_t width,
    uint32_t height,
    const uint8_t* src,
    size_t src_len,
    uint8_t* dst_rgba,
    size_t dst_len,
    bool bt709,
    bool full_range) {
    return qiv_yuv420_rows_to_rgba8888(
        drm_fmt, width, height, 0u, height, src, src_len, dst_rgba, dst_len, bt709, full_range);
}

#ifdef __cplusplus
} // extern "C"
#endif
