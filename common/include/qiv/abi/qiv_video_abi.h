/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_VIDEO_ABI_H
#define QIV_ABI_QIV_VIDEO_ABI_H

#include "qiv_bus_abi.h"
#include "qiv_ring.h"

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#ifdef __linux__
#include <sys/ioctl.h>
#endif
#endif

/* =========================================================================
 * Paravirtualized Hardware Video Decode & Encode ABI (/dev/qiv_video)
 * Compact 192 KiB QivBus shmem + 4 KiB control page; bulk bitstreams and
 * optional CPU YUV420 buffers use bounded order-0 GPA scatter-gather lists.
 * ========================================================================= */
#define QIV_VIDEO_MAGIC                 0x51564944u /* "QVID" */
#define QIV_VIDEO_VERSION               1u

/* Ring + SG-table layout inside QIV_DEV_VIDEO ring_gpa (192 KiB total):
 *   0x00000..0x04000 (16 KiB): req ring (192B hdr + 8192B data = 64 x 128B reqs)
 *   0x04000..0x08000 (16 KiB): rsp ring (192B hdr + 8192B data = 128 x 64B rsps)
 *   0x08000..0x28000 (128 KiB): 4 x 32 KiB SG page-list slots (4096 uint64 GPAs each)
 *   0x28000..0x30000 (32 KiB): reserved / page alignment headroom
 */
#define QIV_VIDEO_REQ_RING_OFFSET       0x00000u
#define QIV_VIDEO_REQ_RING_CAP          8192u
#define QIV_VIDEO_RSP_RING_OFFSET       0x04000u
#define QIV_VIDEO_RSP_RING_CAP          8192u
#define QIV_VIDEO_SG_TABLE_OFFSET       0x08000u
#define QIV_VIDEO_SG_SLOT_COUNT         4u
#define QIV_VIDEO_SG_SLOT_SIZE          32768u
#define QIV_VIDEO_MAX_SG_PAGES          4096u
#define QIV_VIDEO_RING_TOTAL_SIZE       0x30000u /* 192 KiB */
#define QIV_VIDEO_AUX_SIZE              4096u

/* Codec IDs & capability bitmasks */
enum QivVideoCodecId {
    QIV_VIDEO_CODEC_ID_AVC_DEC  = 0u,
    QIV_VIDEO_CODEC_ID_HEVC_DEC = 1u,
    QIV_VIDEO_CODEC_ID_VP9_DEC  = 2u,
    QIV_VIDEO_CODEC_ID_AV1_DEC  = 3u,
    QIV_VIDEO_CODEC_ID_AVC_ENC  = 4u,
    QIV_VIDEO_CODEC_ID_HEVC_ENC = 5u,
    QIV_VIDEO_CODEC_COUNT       = 6u
};

#define QIV_VIDEO_CODEC_AVC_DEC         (1u << QIV_VIDEO_CODEC_ID_AVC_DEC)
#define QIV_VIDEO_CODEC_HEVC_DEC        (1u << QIV_VIDEO_CODEC_ID_HEVC_DEC)
#define QIV_VIDEO_CODEC_VP9_DEC         (1u << QIV_VIDEO_CODEC_ID_VP9_DEC)
#define QIV_VIDEO_CODEC_AV1_DEC         (1u << QIV_VIDEO_CODEC_ID_AV1_DEC)
#define QIV_VIDEO_CODEC_AVC_ENC         (1u << QIV_VIDEO_CODEC_ID_AVC_ENC)
#define QIV_VIDEO_CODEC_HEVC_ENC        (1u << QIV_VIDEO_CODEC_ID_HEVC_ENC)

/* Request opcodes */
#define QIV_VIDEO_OP_CREATE_SESSION     1u
#define QIV_VIDEO_OP_DESTROY_SESSION    2u
#define QIV_VIDEO_OP_CONFIGURE          3u
#define QIV_VIDEO_OP_SUBMIT_DECODE      4u
#define QIV_VIDEO_OP_SUBMIT_ENCODE      5u
#define QIV_VIDEO_OP_FLUSH              6u
#define QIV_VIDEO_OP_DRAIN              7u

/* Request / response flags */
#define QIV_VIDEO_FLAG_CODEC_CONFIG     (1u << 0)
#define QIV_VIDEO_FLAG_KEYFRAME         (1u << 1)
#define QIV_VIDEO_FLAG_EOS              (1u << 2)
#define QIV_VIDEO_FLAG_CPU_YUV_OUT      (1u << 3)
#define QIV_VIDEO_FLAG_CPU_YUV_IN       (1u << 4)
#define QIV_VIDEO_FLAG_OUTPUT_READY     (1u << 5)
#define QIV_VIDEO_FLAG_FORMAT_CHANGED   (1u << 6)
#define QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED (1u << 7)

/* Color aspect bits (packed into uint32_t color_aspect) */
#define QIV_VIDEO_COLOR_BT601           0u
#define QIV_VIDEO_COLOR_BT709           1u
#define QIV_VIDEO_COLOR_BT2020          2u
#define QIV_VIDEO_COLOR_FULL_RANGE      (1u << 8)

/* Negative errno-style status codes */
#define QIV_VIDEO_STATUS_OK             0
#define QIV_VIDEO_STATUS_ENOENT         (-2)
#define QIV_VIDEO_STATUS_EIO            (-5)
#define QIV_VIDEO_STATUS_EAGAIN         (-11)
#define QIV_VIDEO_STATUS_EACCES         (-13)
#define QIV_VIDEO_STATUS_ENODEV         (-19)
#define QIV_VIDEO_STATUS_EINVAL         (-22)
#define QIV_VIDEO_STATUS_ENOSPC         (-28)

/* Hard security bounds */
#define QIV_VIDEO_MIN_DIM               16u
#define QIV_VIDEO_MAX_WIDTH             4096u
#define QIV_VIDEO_MAX_HEIGHT            2160u
#define QIV_VIDEO_MAX_COMPRESSED_BYTES  (4u * 1024u * 1024u)
#define QIV_VIDEO_MAX_RAW_YUV_BYTES     (16u * 1024u * 1024u)
#define QIV_VIDEO_MAX_SESSIONS          16u
#define QIV_VIDEO_MAX_APP_DEC_SESSIONS  4u
#define QIV_VIDEO_MAX_APP_ENC_SESSIONS  2u
#define QIV_VIDEO_TOKEN_BYTES           16u

/* 64-byte hardware capability descriptor exposed to guest via control page & GET_CAPS ioctl */
struct QivVideoCaps {
    uint32_t magic;
    uint32_t version;
    uint32_t supported_codecs_mask;
    uint32_t max_sessions;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t max_compressed_bytes;
    uint32_t max_raw_yuv_bytes;
    uint32_t flags;
    uint32_t active_sessions;
    uint32_t reserved[6];
};

/* 4096-byte control page at QIV_DEV_VIDEO aux_gpa */
struct QivVideoControlPage {
    struct QivVideoCaps caps;
    uint32_t req_ring_offset;
    uint32_t req_ring_size;
    uint32_t rsp_ring_offset;
    uint32_t rsp_ring_size;
    uint32_t sg_table_offset;
    uint32_t sg_slot_count;
    uint32_t sg_slot_size;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t irq_pending;
    uint32_t reserved0[6];
    uint8_t  pad[4096 - 128];
};

/* 128-byte guest -> host video request */
struct QivVideoReq {
    uint64_t req_id;
    uint32_t opcode;
    uint32_t flags;
    uint32_t session_id;
    uint32_t codec_id;
    uint32_t caller_uid;        /* Kernel-stamped effective UID (never trusted from userspace) */
    uint32_t caller_tgid;       /* Kernel-stamped TGID (never trusted from userspace) */
    uint32_t on_behalf_uid;     /* Honored only when caller_uid is a system UID */
    uint32_t color_buffer_id;   /* 0 when using CPU YUV ByteBuffer mode */
    uint8_t  cb_token[QIV_VIDEO_TOKEN_BYTES]; /* 128-bit Gralloc ColorBuffer capability token */
    uint32_t sg_slot;           /* 0..QIV_VIDEO_SG_SLOT_COUNT-1 when sg_page_count > 0 */
    uint32_t sg_page_count;     /* Number of 4 KiB page GPAs stored in sg_slot */
    uint32_t payload_bytes;     /* Input bytes to read from sg_slot (0 if Surface encode) */
    uint32_t out_capacity_bytes;/* Max output bytes host may write back into sg_slot */
    uint64_t pts_us;
    uint32_t width;
    uint32_t height;
    uint32_t bitrate_bps;
    uint32_t fps;
    uint32_t intra_period;
    uint32_t color_aspect;
    uint32_t reserved[6];
};

/* 64-byte host -> guest video completion response */
struct QivVideoRsp {
    uint64_t req_id;
    int32_t  status;
    uint32_t flags;
    uint32_t session_id;
    uint32_t out_bytes;
    uint32_t coded_width;
    uint32_t coded_height;
    uint16_t crop_left;
    uint16_t crop_top;
    uint16_t crop_right;
    uint16_t crop_bottom;
    uint64_t pts_us;
    uint32_t color_aspect;
    uint32_t reserved[3];
};

/* 48-byte /dev/qiv_video CREATE_SESSION ioctl payload */
struct QivVideoCreateSessionIoctl {
    uint32_t codec_id;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t bitrate_bps;
    uint32_t fps;
    uint32_t intra_period;
    uint32_t on_behalf_uid;
    uint32_t color_aspect;
    uint32_t session_id;
    int32_t  status;
    uint32_t reserved0;
};

/* 128-byte /dev/qiv_video SUBMIT / CONFIGURE / FLUSH / DRAIN ioctl payload */
struct QivVideoSubmitIoctl {
    uint32_t opcode;
    uint32_t flags;
    uint32_t session_id;
    uint32_t color_buffer_id;
    uint8_t  cb_token[QIV_VIDEO_TOKEN_BYTES];
    uint64_t in_user_ptr;
    uint64_t out_user_ptr;
    uint32_t in_bytes;
    uint32_t out_capacity_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t bitrate_bps;
    uint32_t fps;
    uint64_t pts_us;
    uint64_t out_pts_us;
    int32_t  status;
    uint32_t out_flags;
    uint32_t out_bytes;
    uint32_t coded_width;
    uint32_t coded_height;
    uint16_t crop_left;
    uint16_t crop_top;
    uint16_t crop_right;
    uint16_t crop_bottom;
    uint32_t color_aspect;
    uint32_t intra_period;
    uint32_t reserved0;
};

#if defined(__KERNEL__) || defined(__linux__)
#define QIV_VIDEO_IOCTL_MAGIC           'V'
#define QIV_VIDEO_IOC_GET_CAPS          _IOR(QIV_VIDEO_IOCTL_MAGIC, 0x01, struct QivVideoCaps)
#define QIV_VIDEO_IOC_CREATE_SESSION    _IOWR(QIV_VIDEO_IOCTL_MAGIC, 0x02, struct QivVideoCreateSessionIoctl)
#define QIV_VIDEO_IOC_DESTROY_SESSION   _IOW(QIV_VIDEO_IOCTL_MAGIC, 0x03, uint32_t)
#define QIV_VIDEO_IOC_SUBMIT            _IOWR(QIV_VIDEO_IOCTL_MAGIC, 0x04, struct QivVideoSubmitIoctl)
#define QIV_VIDEO_IOC_FLUSH             _IOWR(QIV_VIDEO_IOCTL_MAGIC, 0x05, struct QivVideoSubmitIoctl)
#define QIV_VIDEO_IOC_DRAIN             _IOWR(QIV_VIDEO_IOCTL_MAGIC, 0x06, struct QivVideoSubmitIoctl)
#endif

#ifdef __cplusplus
static_assert(sizeof(QivVideoCaps) == 64, "QivVideoCaps must be 64 bytes");
static_assert(sizeof(QivVideoControlPage) == 4096, "QivVideoControlPage must be 4096 bytes");
static_assert(sizeof(QivVideoReq) == 128, "QivVideoReq must be 128 bytes");
static_assert(sizeof(QivVideoRsp) == 64, "QivVideoRsp must be 64 bytes");
static_assert(sizeof(QivVideoCreateSessionIoctl) == 48, "QivVideoCreateSessionIoctl must be 48 bytes");
static_assert(sizeof(QivVideoSubmitIoctl) == 128, "QivVideoSubmitIoctl must be 128 bytes");
static_assert(QIV_VIDEO_SG_TABLE_OFFSET + (QIV_VIDEO_SG_SLOT_COUNT * QIV_VIDEO_SG_SLOT_SIZE) <= QIV_VIDEO_RING_TOTAL_SIZE,
              "SG table slots must fit inside QIV_VIDEO_RING_TOTAL_SIZE");
#else
_Static_assert(sizeof(struct QivVideoCaps) == 64, "QivVideoCaps must be 64 bytes");
_Static_assert(sizeof(struct QivVideoControlPage) == 4096, "QivVideoControlPage must be 4096 bytes");
_Static_assert(sizeof(struct QivVideoReq) == 128, "QivVideoReq must be 128 bytes");
_Static_assert(sizeof(struct QivVideoRsp) == 64, "QivVideoRsp must be 64 bytes");
_Static_assert(sizeof(struct QivVideoCreateSessionIoctl) == 48, "QivVideoCreateSessionIoctl must be 48 bytes");
_Static_assert(sizeof(struct QivVideoSubmitIoctl) == 128, "QivVideoSubmitIoctl must be 128 bytes");
_Static_assert(QIV_VIDEO_SG_TABLE_OFFSET + (QIV_VIDEO_SG_SLOT_COUNT * QIV_VIDEO_SG_SLOT_SIZE) <= QIV_VIDEO_RING_TOTAL_SIZE,
               "SG table slots must fit inside QIV_VIDEO_RING_TOTAL_SIZE");
#endif

#endif /* QIV_ABI_QIV_VIDEO_ABI_H */
