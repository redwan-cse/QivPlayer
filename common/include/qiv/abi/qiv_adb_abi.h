/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_ADB_ABI_H
#define QIV_ABI_QIV_ADB_ABI_H

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_ADB_MAGIC            0x51495641u /* "QIVA" */
#define QIV_ADB_VERSION          1u
#define QIV_ADB_PROTOCOL_VERSION 0x01000001u
#define QIV_ADB_DEFAULT_PORT     5555u
#define QIV_ADB_HEADER_BYTES     24u
#define QIV_ADB_MAX_PAYLOAD      (1024u * 1024u) /* 1 MiB ADB MAXDATA */

/* Bidirectional 2 MiB SPSC shmem geometry inside qiv_adb ring allocation:
 *   offset 0x000000: tx_ring (guest -> host, 192B hdr + 1 MiB data, padded to 0x101000)
 *   offset 0x101000: rx_ring (host -> guest, 192B hdr + 1 MiB data, padded to 0x101000)
 *   total shmem = 0x202000 (2,056 KiB, 4 KiB-aligned)
 */
#define QIV_ADB_RING_CAPACITY    (1024u * 1024u)
#define QIV_ADB_TX_RING_OFFSET   0x000000u
#define QIV_ADB_RX_RING_OFFSET   0x101000u
#define QIV_ADB_RING_SHMEM_SIZE  0x202000u

/* Standard Android ADB wire protocol commands (little-endian ASCII) */
#define QIV_ADB_CMD_SYNC         0x434E5953u /* "SYNC" */
#define QIV_ADB_CMD_CNXN         0x4E584E43u /* "CNXN" */
#define QIV_ADB_CMD_AUTH         0x48545541u /* "AUTH" */
#define QIV_ADB_CMD_OPEN         0x4E45504Fu /* "OPEN" */
#define QIV_ADB_CMD_OKAY         0x59414B4Fu /* "OKAY" */
#define QIV_ADB_CMD_CLSE         0x45534C43u /* "CLSE" */
#define QIV_ADB_CMD_WRTE         0x45545257u /* "WRTE" */

/* 64-byte control page at QivBusDeviceDesc::aux_gpa for session lifecycle */
struct QivAdbControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t host_connected;    /* 1 while host loopback TCP client is connected */
    uint32_t host_session_id;   /* Monotonically incremented on each new TCP client */
    uint32_t guest_ready;       /* 1 while /dev/qiv_adb is open by guest adbd */
    uint32_t guest_session_ack; /* Last host_session_id acknowledged by guest */
    uint32_t tx_ring_offset;    /* Guest -> host SPSC ring offset */
    uint32_t tx_ring_size;      /* sizeof(QivRingHeader) + capacity */
    uint32_t rx_ring_offset;    /* Host -> guest SPSC ring offset */
    uint32_t rx_ring_size;      /* sizeof(QivRingHeader) + capacity */
    uint32_t session_rx_start;  /* rx_ring write_idx where current host_session_id begins */
    uint32_t reserved[5];
};

/* Standard 24-byte Android ADB amessage header */
struct QivAdbMessageHeader {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_check;
    uint32_t magic;
};

#ifdef __cplusplus
static_assert(sizeof(QivAdbControlPage) == 64, "QivAdbControlPage must be 64 bytes");
static_assert(sizeof(QivAdbMessageHeader) == 24, "QivAdbMessageHeader must be 24 bytes");
static_assert(QIV_ADB_CMD_SYNC == (static_cast<uint32_t>('S') | (static_cast<uint32_t>('Y') << 8) | (static_cast<uint32_t>('N') << 16) | (static_cast<uint32_t>('C') << 24)), "SYNC tag");
static_assert(QIV_ADB_CMD_CNXN == (static_cast<uint32_t>('C') | (static_cast<uint32_t>('N') << 8) | (static_cast<uint32_t>('X') << 16) | (static_cast<uint32_t>('N') << 24)), "CNXN tag");
static_assert(QIV_ADB_CMD_AUTH == (static_cast<uint32_t>('A') | (static_cast<uint32_t>('U') << 8) | (static_cast<uint32_t>('T') << 16) | (static_cast<uint32_t>('H') << 24)), "AUTH tag");
static_assert(QIV_ADB_CMD_OPEN == (static_cast<uint32_t>('O') | (static_cast<uint32_t>('P') << 8) | (static_cast<uint32_t>('E') << 16) | (static_cast<uint32_t>('N') << 24)), "OPEN tag");
static_assert(QIV_ADB_CMD_OKAY == (static_cast<uint32_t>('O') | (static_cast<uint32_t>('K') << 8) | (static_cast<uint32_t>('A') << 16) | (static_cast<uint32_t>('Y') << 24)), "OKAY tag");
static_assert(QIV_ADB_CMD_CLSE == (static_cast<uint32_t>('C') | (static_cast<uint32_t>('L') << 8) | (static_cast<uint32_t>('S') << 16) | (static_cast<uint32_t>('E') << 24)), "CLSE tag");
static_assert(QIV_ADB_CMD_WRTE == (static_cast<uint32_t>('W') | (static_cast<uint32_t>('R') << 8) | (static_cast<uint32_t>('T') << 16) | (static_cast<uint32_t>('E') << 24)), "WRTE tag");
#else
_Static_assert(sizeof(struct QivAdbControlPage) == 64, "QivAdbControlPage must be 64 bytes");
_Static_assert(sizeof(struct QivAdbMessageHeader) == 24, "QivAdbMessageHeader must be 24 bytes");
_Static_assert(QIV_ADB_CMD_CNXN == ((uint32_t)'C' | ((uint32_t)'N' << 8) | ((uint32_t)'X' << 16) | ((uint32_t)'N' << 24)), "CNXN tag");
#endif

#endif /* QIV_ABI_QIV_ADB_ABI_H */
