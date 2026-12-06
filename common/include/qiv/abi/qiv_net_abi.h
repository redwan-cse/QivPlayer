/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_NET_ABI_H
#define QIV_ABI_QIV_NET_ABI_H

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_NET_MAGIC           0x514E4554u /* "QNET" */
#define QIV_NET_VERSION         1u
#define QIV_NET_MTU             1500u
#define QIV_NET_MAX_FRAME       1536u

/* 512 KiB QivBus ring shmem layout:
 *   0x00000..0x200BF: TX (guest -> host) SPSC ring (192B hdr + 131072B data)
 *   0x40000..0x600BF: RX (host -> guest) SPSC ring (192B hdr + 131072B data)
 */
#define QIV_NET_RING_CAPACITY   131072u
#define QIV_NET_TX_OFFSET       0x00000u
#define QIV_NET_RX_OFFSET       0x40000u
#define QIV_NET_RING_TOTAL_SIZE 524288u
#define QIV_NET_AUX_SIZE        4096u

/* 8-byte Ethernet frame prefix inside TX/RX SPSC rings */
struct QivNetFrameHeader {
    uint32_t frame_len;
    uint32_t flags;
};

/* 4096-byte control page at QIV_DEV_NET aux_gpa */
struct QivNetControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t tx_ring_offset;
    uint32_t tx_ring_size;
    uint32_t rx_ring_offset;
    uint32_t rx_ring_size;
    uint32_t mtu;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t host_irq_pending;
    uint8_t  mac_addr[6];
    uint16_t reserved0;
    uint64_t tx_packets;
    uint64_t rx_packets;
    uint64_t dropped_packets;
    uint8_t  _pad[4024];
};

#ifdef __cplusplus
static_assert(sizeof(QivNetFrameHeader) == 8, "QivNetFrameHeader must be 8 bytes");
static_assert(sizeof(QivNetControlPage) == 4096, "QivNetControlPage must be 4096 bytes");
#else
_Static_assert(sizeof(struct QivNetFrameHeader) == 8, "QivNetFrameHeader must be 8 bytes");
_Static_assert(sizeof(struct QivNetControlPage) == 4096, "QivNetControlPage must be 4096 bytes");
#endif

#endif /* QIV_ABI_QIV_NET_ABI_H */
