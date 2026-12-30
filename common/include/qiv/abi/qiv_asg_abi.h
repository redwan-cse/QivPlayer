/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_ASG_ABI_H
#define QIV_ABI_QIV_ASG_ABI_H

#include "qiv_bus_abi.h"
#include "qiv_ring.h"

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#ifdef __linux__
#include <sys/ioctl.h>
#endif
#endif

/* =========================================================================
 * Paravirtualized Graphics Address Space (qiv_asg) Shared-Memory ABI
 * Fixed GPA aperture: [0xC000_0000, 0xDFFF_FFFF) = 512 MiB (128 x 4 MiB)
 * ========================================================================= */
#define QIV_ASG_MAGIC                 0x47534151u /* "QASG" */
#define QIV_ASG_VERSION               2u

#define QIV_ASG_SLOT_SIZE             (4ULL * 1024ULL * 1024ULL) /* 4 MiB per context */
#define QIV_ASG_MAX_CONTEXTS          128u                       /* 128 * 4 MiB = 512 MiB */

/* Per-context 4 MiB slot layout (GPA = QIV_GPA_ASG_BASE + ctx_id * 4 MiB) */
#define QIV_ASG_CTX_HEADER_OFFSET     0x000000u
#define QIV_ASG_CTX_HEADER_SIZE       0x001000u /* 4 KiB QivAsgContextHeader */

#define QIV_ASG_TO_HOST_OFFSET        0x001000u
#define QIV_ASG_TO_HOST_RING_CAPACITY (2u * 1024u * 1024u) /* 2 MiB power-of-2 ring */
#define QIV_ASG_TO_HOST_REGION_SIZE   0x201000u            /* 4 KiB header + 2 MiB data */

#define QIV_ASG_FROM_HOST_OFFSET      0x202000u
#define QIV_ASG_FROM_HOST_RING_CAPACITY (1u * 1024u * 1024u) /* 1 MiB power-of-2 ring */
#define QIV_ASG_FROM_HOST_REGION_SIZE 0x101000u              /* 4 KiB header + 1 MiB data */

#define QIV_ASG_SCRATCH_OFFSET        0x303000u
#define QIV_ASG_SCRATCH_SIZE          0x0FD000u /* 1012 KiB reserved for bulk transfers */

/* QivBus control ring & aux page layout for QIV_DEV_ASG */
#define QIV_ASG_CTRL_RING_TOTAL_SIZE  (64u * 1024u)
#define QIV_ASG_CTRL_REQ_OFFSET       0u
#define QIV_ASG_CTRL_RSP_OFFSET       (32u * 1024u)
#define QIV_ASG_CTRL_RING_CAPACITY    (16u * 1024u)
#define QIV_ASG_CTRL_RING_REGION_SIZE (32u * 1024u)
#define QIV_ASG_CTRL_AUX_SIZE         4096u

/* Control ring opcodes:
 * - CREATE_CTX:   arg0 = kernel-reported tgid, arg1 = effective uid (initial user_ns).
 * - DESTROY_CTX:  ctx_id = context slot to destroy.
 * - ABORT_CREATE: arg0 = abandoned CREATE_CTX req_id to destroy if host created a slot. */
#define QIV_ASG_CTRL_CREATE_CTX       1u
#define QIV_ASG_CTRL_DESTROY_CTX      2u
#define QIV_ASG_CTRL_ABORT_CREATE     3u
#define QIV_ASG_CTRL_QUERY_MEMTRACK   4u

/* Context states */
#define QIV_ASG_CTX_STATE_FREE        0u
#define QIV_ASG_CTX_STATE_ACTIVE      1u
#define QIV_ASG_CTX_STATE_ERROR       2u

/* Host DXGI/DWM VBlank telemetry flags published into QivAsgControlPage::vblank */
#define QIV_ASG_VBLANK_FLAG_VALID     (1u << 0)
#define QIV_ASG_VBLANK_FLAG_VSYNC     (1u << 1)
#define QIV_ASG_VBLANK_FLAG_IDLE_CAP  (1u << 2)

/* Guest dma_fence / sync_file completion ring & quotas (Phase 7B.6A, additive in v2) */
#define QIV_ASG_SYNC_RING_SIZE        64u
#define QIV_ASG_SYNC_FLAG_SIGNALED    (1u << 0)
#define QIV_ASG_MAX_FENCES_PER_FH     64u
#define QIV_ASG_MAX_FENCES_GLOBAL     512u

/* 64-byte seqlocked host VBlank telemetry (cache-line aligned at offset 320).
 * Host writes seq odd -> fields -> seq even; guest kernel reads via bounded seqlock retry. */
struct QivAsgVblankTelemetry {
    uint32_t seq;
    uint32_t flags;
    uint64_t host_vblank_ns;
    uint64_t host_period_ns;
    uint64_t host_vblank_count;
    uint32_t target_refresh_hz;
    uint32_t reserved0;
    uint64_t host_qpc_now_ns;
    uint64_t reserved1[2];
};

/* 4096-byte control page at QIV_DEV_ASG aux_gpa */
struct QivAsgControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t max_contexts;
    uint32_t reserved0;
    uint64_t aperture_gpa;
    uint64_t aperture_size;
    uint64_t slot_size;
    uint32_t ctrl_req_offset;
    uint32_t ctrl_req_size;
    uint32_t ctrl_rsp_offset;
    uint32_t ctrl_rsp_size;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t ctrl_irq_pending;
    uint32_t reserved1;
    uint8_t pad0[128 - 72];

    /* Cache-line isolated guest -> host per-context wakeup bitmap (128 contexts) */
    uint64_t notify_bitmap[2];
    uint8_t pad1[64 - 16];

    /* Cache-line isolated host -> guest per-context IRQ bitmap (128 contexts) */
    uint64_t irq_bitmap[2];
    uint8_t pad2[64 - 16];

    /* Cache-line isolated Vulkan SyncThread completion telemetry (offset 256) */
    uint64_t last_signaled_sync_id;
    uint64_t sync_irq_count;
    uint8_t pad3_pre[320 - 256 - 16];

    /* Cache-line isolated host DXGI/DWM VBlank telemetry (offset 320, additive in v2) */
    struct QivAsgVblankTelemetry vblank;

    /* Cache-line isolated Vulkan/HWC3 sync_file completion ring (offset 384, additive in v2) */
    uint32_t sync_done_head;
    uint32_t sync_reset_epoch;
    uint64_t sync_done_ids[QIV_ASG_SYNC_RING_SIZE];
    uint8_t pad3[4096 - 384 - 8 - (QIV_ASG_SYNC_RING_SIZE * 8)];
};

/* 4096-byte per-context header at offset 0 of each 4 MiB slot */
struct QivAsgContextHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t ctx_id;
    uint32_t state;
    uint32_t flags;
    uint32_t host_error;
    uint32_t to_host_offset;
    uint32_t to_host_size;
    uint32_t from_host_offset;
    uint32_t from_host_size;
    uint32_t guest_sleeping;
    uint32_t reserved0;
    uint64_t frames_presented;
    uint64_t last_color_buffer;
    uint8_t reserved[4096 - 64];
};

/* 64-byte guest -> host control request */
struct QivAsgCtrlReq {
    uint32_t opcode;
    uint32_t flags;
    uint32_t ctx_id;
    uint32_t reserved0;
    uint64_t req_id;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    uint64_t arg3;
    uint64_t arg4;
};

/* 64-byte host -> guest control response */
struct QivAsgCtrlRsp {
    uint32_t opcode;
    uint32_t status; /* 0 = OK, non-zero = negative/positive errno code */
    uint32_t ctx_id;
    uint32_t reserved0;
    uint64_t req_id;
    uint64_t slot_gpa;
    uint64_t slot_size;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
};

/* 32-byte Linux /dev/qiv_asg CREATE_CTX ioctl payload */
struct QivAsgCreateCtxIoctl {
    uint32_t flags;
    uint32_t ctx_id;
    uint64_t slot_size;
    uint64_t to_host_offset;
    uint64_t from_host_offset;
};

/* 16-byte Linux /dev/qiv_asg CREATE_SYNC_FENCE ioctl payload */
struct QivAsgSyncFenceIoctl {
    uint64_t sync_id;
    int32_t out_fd;
    uint32_t flags;
};

/* 24-byte Linux /dev/qiv_asg QUERY_MEMTRACK ioctl payload (root/system euid only).
 * If target_pid > 0, kernel resolves target_pid -> effective uid under RCU;
 * if target_pid == 0, kernel queries target_uid directly. */
struct QivAsgMemtrackIoctl {
    uint32_t target_uid;
    int32_t target_pid;
    uint64_t gl_bytes;
    uint64_t gfx_bytes;
};

static inline int qiv_asg_sync_quota_allows(uint32_t fh_pending, uint32_t global_pending) {
    return (fh_pending < QIV_ASG_MAX_FENCES_PER_FH &&
            global_pending < QIV_ASG_MAX_FENCES_GLOBAL) ? 1 : 0;
}

static inline int qiv_asg_sync_id_owned_by_ctx(uint64_t sync_id, uint32_t ctx_id) {
    const uint64_t expected_hi = (uint64_t)(ctx_id + 1u);
    const uint64_t actual_hi = sync_id >> 48;
    const uint64_t seq_lo = sync_id & 0x0000FFFFFFFFFFFFULL;
    return (actual_hi == expected_hi && seq_lo != 0ULL) ? 1 : 0;
}

static inline int qiv_asg_memtrack_caller_allowed(uint32_t caller_euid) {
    return (caller_euid == 0u || caller_euid == 1000u) ? 1 : 0;
}

#if defined(__KERNEL__) || defined(__linux__)
#define QIV_ASG_IOCTL_MAGIC             'Q'
#define QIV_ASG_IOCTL_CREATE_CTX        _IOWR(QIV_ASG_IOCTL_MAGIC, 0x01, struct QivAsgCreateCtxIoctl)
#define QIV_ASG_IOCTL_NOTIFY            _IO(QIV_ASG_IOCTL_MAGIC, 0x02)
#define QIV_ASG_IOCTL_WAIT              _IOW(QIV_ASG_IOCTL_MAGIC, 0x03, uint32_t)
#define QIV_ASG_IOCTL_GET_VBLANK        _IOR(QIV_ASG_IOCTL_MAGIC, 0x14, struct QivAsgVblankTelemetry)
#define QIV_ASG_IOCTL_CREATE_SYNC_FENCE _IOWR(QIV_ASG_IOCTL_MAGIC, 0x15, struct QivAsgSyncFenceIoctl)
#define QIV_ASG_IOCTL_QUERY_MEMTRACK    _IOWR(QIV_ASG_IOCTL_MAGIC, 0x16, struct QivAsgMemtrackIoctl)
/* Pass QIV_ASG_RESET_EPOCH_QUERY (0xFFFFFFFFu) to snapshot current sync_reset_epoch immediately;
 * pass a previously observed epoch to sleep at 0% CPU until the host GPU worker resets. */
#define QIV_ASG_RESET_EPOCH_QUERY       0xFFFFFFFFu
#define QIV_ASG_IOCTL_WAIT_RESET        _IOWR(QIV_ASG_IOCTL_MAGIC, 0x17, uint32_t)
#endif

#ifdef __cplusplus
static_assert(sizeof(QivAsgControlPage) == 4096, "QivAsgControlPage must be 4096 bytes");
static_assert(sizeof(QivAsgVblankTelemetry) == 64, "QivAsgVblankTelemetry must be 64 bytes");
static_assert(offsetof(QivAsgControlPage, notify_bitmap) == 128, "notify_bitmap must be cache-line aligned at 128");
static_assert(offsetof(QivAsgControlPage, irq_bitmap) == 192, "irq_bitmap must be cache-line aligned at 192");
static_assert(offsetof(QivAsgControlPage, last_signaled_sync_id) == 256, "last_signaled_sync_id must be cache-line aligned at 256");
static_assert(offsetof(QivAsgControlPage, vblank) == 320, "vblank must be cache-line aligned at 320");
static_assert(offsetof(QivAsgControlPage, sync_done_head) == 384, "sync_done_head must be cache-line aligned at 384");
static_assert(offsetof(QivAsgControlPage, sync_reset_epoch) == 388, "sync_reset_epoch must be at 388");
static_assert(offsetof(QivAsgControlPage, sync_done_ids) == 392, "sync_done_ids must be at 392");
static_assert((QIV_ASG_SYNC_RING_SIZE & (QIV_ASG_SYNC_RING_SIZE - 1u)) == 0u,
              "QIV_ASG_SYNC_RING_SIZE must be a power of two");
static_assert(sizeof(QivAsgSyncFenceIoctl) == 16, "QivAsgSyncFenceIoctl must be 16 bytes");
static_assert(sizeof(QivAsgMemtrackIoctl) == 24, "QivAsgMemtrackIoctl must be 24 bytes");
static_assert(sizeof(QivAsgContextHeader) == 4096, "QivAsgContextHeader must be 4096 bytes");
static_assert(sizeof(QivAsgCtrlReq) == 64, "QivAsgCtrlReq must be 64 bytes");
static_assert(sizeof(QivAsgCtrlRsp) == 64, "QivAsgCtrlRsp must be 64 bytes");
static_assert(sizeof(QivAsgCreateCtxIoctl) == 32, "QivAsgCreateCtxIoctl must be 32 bytes");
static_assert(static_cast<uint64_t>(QIV_ASG_MAX_CONTEXTS) * QIV_ASG_SLOT_SIZE == QIV_GPA_ASG_SIZE,
              "ASG slots must cover QIV_GPA_ASG_SIZE exactly");
static_assert(QIV_ASG_FROM_HOST_OFFSET + QIV_ASG_FROM_HOST_REGION_SIZE <= QIV_ASG_SLOT_SIZE,
              "ASG rings must fit inside 4 MiB slot");
#else
_Static_assert(sizeof(struct QivAsgControlPage) == 4096, "QivAsgControlPage must be 4096 bytes");
_Static_assert(sizeof(struct QivAsgVblankTelemetry) == 64, "QivAsgVblankTelemetry must be 64 bytes");
_Static_assert(offsetof(struct QivAsgControlPage, notify_bitmap) == 128,
               "notify_bitmap must be cache-line aligned at 128");
_Static_assert(offsetof(struct QivAsgControlPage, irq_bitmap) == 192,
               "irq_bitmap must be cache-line aligned at 192");
_Static_assert(offsetof(struct QivAsgControlPage, last_signaled_sync_id) == 256,
               "last_signaled_sync_id must be cache-line aligned at 256");
_Static_assert(offsetof(struct QivAsgControlPage, vblank) == 320,
               "vblank must be cache-line aligned at 320");
_Static_assert(offsetof(struct QivAsgControlPage, sync_done_head) == 384,
               "sync_done_head must be cache-line aligned at 384");
_Static_assert(offsetof(struct QivAsgControlPage, sync_reset_epoch) == 388,
               "sync_reset_epoch must be at 388");
_Static_assert(offsetof(struct QivAsgControlPage, sync_done_ids) == 392,
               "sync_done_ids must be at 392");
_Static_assert((QIV_ASG_SYNC_RING_SIZE & (QIV_ASG_SYNC_RING_SIZE - 1u)) == 0u,
               "QIV_ASG_SYNC_RING_SIZE must be a power of two");
_Static_assert(sizeof(struct QivAsgSyncFenceIoctl) == 16, "QivAsgSyncFenceIoctl must be 16 bytes");
_Static_assert(sizeof(struct QivAsgMemtrackIoctl) == 24, "QivAsgMemtrackIoctl must be 24 bytes");
_Static_assert(sizeof(struct QivAsgContextHeader) == 4096, "QivAsgContextHeader must be 4096 bytes");
_Static_assert(sizeof(struct QivAsgCtrlReq) == 64, "QivAsgCtrlReq must be 64 bytes");
_Static_assert(sizeof(struct QivAsgCtrlRsp) == 64, "QivAsgCtrlRsp must be 64 bytes");
_Static_assert(sizeof(struct QivAsgCreateCtxIoctl) == 32, "QivAsgCreateCtxIoctl must be 32 bytes");
_Static_assert((uint64_t)QIV_ASG_MAX_CONTEXTS * QIV_ASG_SLOT_SIZE == QIV_GPA_ASG_SIZE,
               "ASG slots must cover QIV_GPA_ASG_SIZE exactly");
_Static_assert(QIV_ASG_FROM_HOST_OFFSET + QIV_ASG_FROM_HOST_REGION_SIZE <= QIV_ASG_SLOT_SIZE,
               "ASG rings must fit inside 4 MiB slot");
#endif

#endif /* QIV_ABI_QIV_ASG_ABI_H */
