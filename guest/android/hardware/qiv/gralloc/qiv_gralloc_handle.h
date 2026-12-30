// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Magic tag "QGRA" (0x51475241) identifying QivPlayer's opaque Gralloc native_handle_t.
#define QIV_GRALLOC_HANDLE_MAGIC 0x51475241u
#define QIV_GRALLOC_HANDLE_VERSION 12 /* sizeof(native_handle_t) header = 3 * int32_t */
// High flag bit ORed into rcCreateColorBuffer internalFormat by Android Gralloc IAllocator
// so the first client IMapper::importBuffer() adopts ref_count=1 instead of leaking VRAM.
#define QIV_COLOR_BUFFER_FLAG_PENDING_ADOPT 0x80000000u

// Subset of Android HardwareBuffer / Gralloc usage bits relevant to shadow-memory policy.
#define QIV_GRALLOC_USAGE_SW_READ_RARELY    (1ULL << 1)
#define QIV_GRALLOC_USAGE_SW_READ_OFTEN     (1ULL << 2)
#define QIV_GRALLOC_USAGE_SW_READ_MASK      (0x0FULL)
#define QIV_GRALLOC_USAGE_SW_WRITE_RARELY   (1ULL << 5)
#define QIV_GRALLOC_USAGE_SW_WRITE_OFTEN    (1ULL << 6)
#define QIV_GRALLOC_USAGE_SW_WRITE_MASK     (0xF0ULL)
#define QIV_GRALLOC_USAGE_GPU_TEXTURE       (1ULL << 8)
#define QIV_GRALLOC_USAGE_GPU_RENDER_TARGET (1ULL << 9)
#define QIV_GRALLOC_USAGE_COMPOSER_OVERLAY  (1ULL << 11)
#define QIV_GRALLOC_USAGE_VIDEO_ENCODER     (1ULL << 16)
#define QIV_GRALLOC_USAGE_VIDEO_DECODER     (1ULL << 22)

// Binary-compatible with Android's native_handle_t:
//   int version; int numFds; int numInts; int data[numFds + numInts];
// When GPU-only (num_fds == 0), shadow_fd == -1 and NO guest RAM memfd is allocated.
typedef struct QivGrallocHandle {
    int32_t version;
    int32_t num_fds;
    int32_t num_ints;
    int32_t shadow_fd;      // FD slot (0 if num_fds == 1, else -1 sentinel in int payload)
    uint32_t magic;         // QIV_GRALLOC_HANDLE_MAGIC
    uint32_t host_handle;   // Host AngleBackend ColorBuffer ID
    uint32_t width;
    uint32_t height;
    uint32_t stride;        // Pixels per row
    uint32_t drm_format;    // FourCC DRM format (e.g. DRM_FORMAT_ABGR8888)
    uint32_t usage_lo;
    uint32_t usage_hi;
    uint32_t cb_token[4];   // 128-bit capability from the host. Never log it.
} QivGrallocHandle;

#define QIV_GRALLOC_HANDLE_NUM_INTS 12
#define QIV_GRALLOC_TOKEN_BYTES 16

static inline bool qiv_gralloc_token_is_zero(const uint32_t token[4]) {
    if (!token) {
        return true;
    }
    return (token[0] | token[1] | token[2] | token[3]) == 0u;
}

static inline bool qiv_gralloc_needs_shadow_mem(uint64_t usage) {
    return (usage & (QIV_GRALLOC_USAGE_SW_READ_MASK | QIV_GRALLOC_USAGE_SW_WRITE_MASK)) != 0ULL;
}

static inline bool qiv_gralloc_yuv_needs_shadow_mem(uint64_t usage) {
    // Hardware video decode surfaces without CPU read/write usage render directly into host
    // D3D11 ColorBuffers over /dev/qiv_video, so they need zero guest shadow RAM.
    // Software codecs (mediaswcodec) and Camera2 always pass SW_READ/SW_WRITE or omit
    // VIDEO_DECODER and retain their multi-plane shadow memfd.
    if ((usage & QIV_GRALLOC_USAGE_VIDEO_DECODER) != 0ULL && !qiv_gralloc_needs_shadow_mem(usage)) {
        return false;
    }
    return true;
}

static inline void qiv_gralloc_handle_init(
    QivGrallocHandle* out,
    uint32_t host_handle,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t drm_format,
    uint64_t usage,
    int32_t shadow_fd,
    const uint8_t cb_token[QIV_GRALLOC_TOKEN_BYTES]) {
    if (!out) {
        return;
    }
    out->version = QIV_GRALLOC_HANDLE_VERSION;
    out->num_fds = (shadow_fd >= 0) ? 1 : 0;
    out->num_ints = QIV_GRALLOC_HANDLE_NUM_INTS;
    out->shadow_fd = shadow_fd;
    out->magic = QIV_GRALLOC_HANDLE_MAGIC;
    out->host_handle = host_handle;
    out->width = width;
    out->height = height;
    out->stride = (stride >= width) ? stride : width;
    out->drm_format = drm_format;
    out->usage_lo = (uint32_t)(usage & 0xFFFFFFFFULL);
    out->usage_hi = (uint32_t)((usage >> 32) & 0xFFFFFFFFULL);
    if (cb_token) {
        memcpy(out->cb_token, cb_token, QIV_GRALLOC_TOKEN_BYTES);
    } else {
        memset(out->cb_token, 0, sizeof(out->cb_token));
    }
}

static inline uint64_t qiv_gralloc_handle_usage(const QivGrallocHandle* h) {
    if (!h) {
        return 0ULL;
    }
    return ((uint64_t)h->usage_hi << 32) | (uint64_t)h->usage_lo;
}

static inline bool qiv_gralloc_handle_is_valid(const QivGrallocHandle* h) {
    if (!h) {
        return false;
    }
    // Validate native_handle_t header counts BEFORE reading extended fields past native_handle_t.
    if (h->num_ints != QIV_GRALLOC_HANDLE_NUM_INTS) {
        return false;
    }
    if (h->num_fds != 0 && h->num_fds != 1) {
        return false;
    }
    if (h->magic != QIV_GRALLOC_HANDLE_MAGIC) {
        return false;
    }
    if (h->num_fds == 1 && h->shadow_fd < 0) {
        return false;
    }
    if (h->host_handle == 0u || h->width == 0u || h->height == 0u ||
        h->width > 8192u || h->height > 8192u || h->stride < h->width) {
        return false;
    }
    if (qiv_gralloc_token_is_zero(h->cb_token)) {
        return false;
    }
    return true;
}

static inline bool qiv_gralloc_validate_lock_rect(
    uint32_t buf_w,
    uint32_t buf_h,
    int32_t x,
    int32_t y,
    int32_t w,
    int32_t h) {
    if (buf_w == 0u || buf_h == 0u || x < 0 || y < 0 || w <= 0 || h <= 0) {
        return false;
    }
    const uint64_t x_end = (uint64_t)(uint32_t)x + (uint64_t)(uint32_t)w;
    const uint64_t y_end = (uint64_t)(uint32_t)y + (uint64_t)(uint32_t)h;
    return x_end <= (uint64_t)buf_w && y_end <= (uint64_t)buf_h;
}

#ifdef __cplusplus
} // extern "C"
#endif
