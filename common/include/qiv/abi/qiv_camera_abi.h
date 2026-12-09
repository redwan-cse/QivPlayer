/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_CAMERA_ABI_H
#define QIV_ABI_QIV_CAMERA_ABI_H

#include <qiv/abi/qiv_bus_abi.h>

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_CAMERA_MAGIC                0x5143414Du /* "QCAM" */
#define QIV_CAMERA_VERSION              1u
#define QIV_CAMERA_NUM_SLOTS            3u
#define QIV_CAMERA_MAX_WIDTH            1280u
#define QIV_CAMERA_MAX_HEIGHT           720u
#define QIV_CAMERA_FMT_NV12             1u

/* Page-aligned triple-buffer slot: 338 * 4096 = 1,384,448 >= 1280 * 720 * 3 / 2 (1,382,400) */
#define QIV_CAMERA_SLOT_SIZE            1384448u
#define QIV_CAMERA_RING_TOTAL_SIZE      (QIV_CAMERA_NUM_SLOTS * QIV_CAMERA_SLOT_SIZE)
#define QIV_CAMERA_AUX_SIZE             4096u

#define QIV_CAMERA_STATE_STOPPED        0u
#define QIV_CAMERA_STATE_RUNNING        1u

#define QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE (1u << 0)
#define QIV_CAMERA_STATUS_FRAME_READY       (1u << 1)

#define QIV_CAMERA_IOC_START            0x51430001u
#define QIV_CAMERA_IOC_STOP             0x51430002u
#define QIV_CAMERA_IOC_GET_INFO         0x51430003u

struct QivCameraStartParams {
    uint32_t camera_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
};

struct QivCameraFrameInfo {
    uint32_t status_flags;
    uint32_t active_slot;
    uint32_t frame_seq;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t reserved0;
    uint64_t timestamp_ns;
};

/* 4096-byte control page at QIV_DEV_CAMERA aux_gpa */
struct QivCameraControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t num_slots;
    uint32_t slot_size;
    uint32_t stream_state;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t camera_id;
    uint32_t req_width;
    uint32_t req_height;
    uint32_t req_fps;
    uint32_t status_flags;
    uint32_t active_slot;
    uint32_t frame_seq;
    uint32_t frame_width;
    uint32_t frame_height;
    uint32_t frame_stride;
    uint32_t frame_format;
    uint64_t frame_timestamp_ns;
    uint8_t  _pad[4016];
};

#ifdef __cplusplus
static_assert(sizeof(QivCameraStartParams) == 16, "QivCameraStartParams must be 16 bytes");
static_assert(sizeof(QivCameraFrameInfo) == 40, "QivCameraFrameInfo must be 40 bytes");
static_assert(sizeof(QivCameraControlPage) == 4096, "QivCameraControlPage must be 4096 bytes");
static_assert((QIV_CAMERA_SLOT_SIZE % 4096u) == 0u, "QIV_CAMERA_SLOT_SIZE must be 4 KiB aligned");
static_assert(QIV_CAMERA_SLOT_SIZE >= (QIV_CAMERA_MAX_WIDTH * QIV_CAMERA_MAX_HEIGHT * 3u) / 2u,
              "QIV_CAMERA_SLOT_SIZE must hold 1280x720 NV12");
#else
_Static_assert(sizeof(struct QivCameraStartParams) == 16, "QivCameraStartParams must be 16 bytes");
_Static_assert(sizeof(struct QivCameraFrameInfo) == 40, "QivCameraFrameInfo must be 40 bytes");
_Static_assert(sizeof(struct QivCameraControlPage) == 4096, "QivCameraControlPage must be 4096 bytes");
_Static_assert((QIV_CAMERA_SLOT_SIZE % 4096u) == 0u, "QIV_CAMERA_SLOT_SIZE must be 4 KiB aligned");
_Static_assert(QIV_CAMERA_SLOT_SIZE >= (QIV_CAMERA_MAX_WIDTH * QIV_CAMERA_MAX_HEIGHT * 3u) / 2u,
               "QIV_CAMERA_SLOT_SIZE must hold 1280x720 NV12");
#endif

#endif /* QIV_ABI_QIV_CAMERA_ABI_H */
