/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_BALLOON_ABI_H
#define QIV_ABI_QIV_BALLOON_ABI_H

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_BALLOON_MAGIC             0x5142414Cu /* "QBAL" */
#define QIV_BALLOON_VERSION           1u
#define QIV_BALLOON_MAX_SLABS         128u /* Up to 8 GiB of 64 MiB slabs */

/* 64 KiB QivBus ring shmem layout:
 *   0x0000..0x40BF: host -> guest SPSC ring (192B hdr + 16384B data)
 *   0x8000..0xC0BF: guest -> host SPSC ring (192B hdr + 16384B data)
 */
#define QIV_BALLOON_RING_CAPACITY     16384u
#define QIV_BALLOON_H2G_OFFSET        0x0000u
#define QIV_BALLOON_G2H_OFFSET        0x8000u
#define QIV_BALLOON_RING_TOTAL_SIZE   65536u
#define QIV_BALLOON_AUX_SIZE          4096u

enum QivBalloonOpcode {
    QIV_BALLOON_OP_DEFLATE_SLAB = 1u,
    QIV_BALLOON_OP_INFLATE_SLAB = 2u,
    QIV_BALLOON_OP_QUERY_STATS  = 3u
};

enum QivBalloonStatus {
    QIV_BALLOON_STATUS_OK    = 0u,
    QIV_BALLOON_STATUS_BUSY  = 1u,
    QIV_BALLOON_STATUS_INVAL = 2u,
    QIV_BALLOON_STATUS_NOMEM = 3u
};

/* 4096-byte control page at QIV_DEV_BALLOON aux_gpa */
struct QivBalloonControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t h2g_ring_offset;
    uint32_t h2g_ring_size;
    uint32_t g2h_ring_offset;
    uint32_t g2h_ring_size;
    uint32_t max_slabs;
    uint32_t reserved0;
    uint64_t slab_size;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t host_irq_pending;
    uint32_t reserved1;
    uint8_t  _pad[4040];
};

/* 64-byte host -> guest balloon request */
struct QivBalloonReq {
    uint64_t req_id;
    uint32_t opcode;
    uint32_t slab_index;
    uint64_t slab_gpa;
    uint64_t slab_size;
    uint64_t reserved[4];
};

/* 64-byte guest -> host balloon response */
struct QivBalloonRsp {
    uint64_t req_id;
    uint32_t status;
    uint32_t slab_index;
    uint64_t guest_mem_total_kb;
    uint64_t guest_mem_free_kb;
    uint64_t guest_mem_avail_kb;
    uint64_t guest_zram_used_kb;
    uint32_t ballooned_slabs;
    uint32_t reserved0;
    uint64_t reserved1;
};

#ifdef __cplusplus
static_assert(sizeof(QivBalloonControlPage) == 4096, "QivBalloonControlPage must be 4096 bytes");
static_assert(sizeof(QivBalloonReq) == 64, "QivBalloonReq must be 64 bytes");
static_assert(sizeof(QivBalloonRsp) == 64, "QivBalloonRsp must be 64 bytes");
#else
_Static_assert(sizeof(struct QivBalloonControlPage) == 4096, "QivBalloonControlPage must be 4096 bytes");
_Static_assert(sizeof(struct QivBalloonReq) == 64, "QivBalloonReq must be 64 bytes");
_Static_assert(sizeof(struct QivBalloonRsp) == 64, "QivBalloonRsp must be 64 bytes");
#endif

#endif /* QIV_ABI_QIV_BALLOON_ABI_H */
