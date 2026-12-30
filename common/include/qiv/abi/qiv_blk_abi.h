/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_BLK_ABI_H
#define QIV_ABI_QIV_BLK_ABI_H

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_BLK_MAGIC            0x51495644u /* "QIVD" */
#define QIV_BLK_VERSION          1u
#define QIV_BLK_SECTOR_SIZE      512u
#define QIV_BLK_MAX_SEG_BYTES    (1024u * 1024u) /* 1 MiB max single request */

#define QIV_BLK_FLAG_READONLY    (1u << 0)
#define QIV_BLK_FLAG_FLUSH       (1u << 1)
#define QIV_BLK_FLAG_DISCARD     (1u << 2)

/* Default ring buffer geometry inside a qiv_blk device's shmem allocation:
 *   offset 0x0000: req ring (guest -> host, 192B hdr + 16384B data = 256 x 64B reqs)
 *   offset 0x5000: rsp ring (host -> guest, 192B hdr + 16384B data = 512 x 32B rsps)
 *   total shmem = 0xA000 (40 KiB, 4 KiB-aligned)
 */
#define QIV_BLK_REQ_RING_OFFSET  0x0000u
#define QIV_BLK_REQ_RING_CAP     16384u
#define QIV_BLK_RSP_RING_OFFSET  0x5000u
#define QIV_BLK_RSP_RING_CAP     16384u
#define QIV_BLK_RING_SHMEM_SIZE  0xA000u

enum QivBlkOp {
    QIV_BLK_OP_READ    = 0,
    QIV_BLK_OP_WRITE   = 1,
    QIV_BLK_OP_FLUSH   = 2,
    QIV_BLK_OP_DISCARD = 3
};

enum QivBlkStatus {
    QIV_BLK_STATUS_OK    = 0,
    QIV_BLK_STATUS_IOERR = 1,
    QIV_BLK_STATUS_RO    = 2,
    QIV_BLK_STATUS_INVAL = 3
};

/* 64-byte config page mapped at QivBusDeviceDesc::aux_gpa */
struct QivBlkConfig {
    uint32_t magic;
    uint32_t version;
    uint64_t capacity_sectors;
    uint32_t sector_size;
    uint32_t flags;
    uint32_t max_segment_bytes;
    uint32_t req_ring_offset;
    uint32_t req_ring_size;
    uint32_t rsp_ring_offset;
    uint32_t rsp_ring_size;
    uint32_t reserved[5];
};

/* 64-byte guest -> host DMA block I/O descriptor */
struct QivBlkRequest {
    uint64_t req_id;
    uint32_t op;
    uint32_t flags;
    uint64_t sector;
    uint64_t guest_gpa;
    uint32_t length;
    uint32_t reserved[7];
};

/* 32-byte host -> guest DMA completion descriptor */
struct QivBlkCompletion {
    uint64_t req_id;
    uint32_t status;
    uint32_t bytes_transferred;
    uint32_t reserved[4];
};

#ifdef __cplusplus
static_assert(sizeof(QivBlkConfig) == 64, "QivBlkConfig must be 64 bytes");
static_assert(sizeof(QivBlkRequest) == 64, "QivBlkRequest must be 64 bytes");
static_assert(sizeof(QivBlkCompletion) == 32, "QivBlkCompletion must be 32 bytes");
#else
_Static_assert(sizeof(struct QivBlkConfig) == 64, "QivBlkConfig must be 64 bytes");
_Static_assert(sizeof(struct QivBlkRequest) == 64, "QivBlkRequest must be 64 bytes");
_Static_assert(sizeof(struct QivBlkCompletion) == 32, "QivBlkCompletion must be 32 bytes");
#endif

#endif /* QIV_ABI_QIV_BLK_ABI_H */
