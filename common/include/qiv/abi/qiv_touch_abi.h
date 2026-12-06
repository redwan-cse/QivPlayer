/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_TOUCH_ABI_H
#define QIV_ABI_QIV_TOUCH_ABI_H

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_TOUCH_MAGIC           0x51544348u /* "QTCH" */
#define QIV_TOUCH_VERSION         1u
#define QIV_TOUCH_MAX_SLOTS       10u
#define QIV_TOUCH_ABS_MAX         32767u

/* 64 KiB QivBus ring shmem layout (host -> guest unidirectional input ring):
 *   0x0000..0x80BF: host -> guest SPSC ring (192B hdr + 32768B data = 170 events)
 */
#define QIV_TOUCH_RING_CAPACITY   32768u
#define QIV_TOUCH_H2G_OFFSET      0x0000u
#define QIV_TOUCH_RING_TOTAL_SIZE 65536u
#define QIV_TOUCH_AUX_SIZE        4096u

enum QivInputEventKind {
    QIV_INPUT_KIND_TOUCH_FRAME = 1u,
    QIV_INPUT_KIND_KEY         = 2u,
    QIV_INPUT_KIND_SCROLL      = 3u
};

/* 16-byte MT Type B slot descriptor */
struct QivTouchSlot {
    int32_t  tracking_id; /* -1 = inactive/UP, >= 0 = active contact ID */
    uint16_t x;           /* 0..QIV_TOUCH_ABS_MAX normalized X */
    uint16_t y;           /* 0..QIV_TOUCH_ABS_MAX normalized Y */
    uint16_t pressure;    /* 0..255 */
    uint16_t touch_major; /* 0..255 contact major axis */
    uint32_t reserved;
};

/* 192-byte fixed host -> guest input event */
struct QivInputEvent {
    uint32_t kind;
    uint32_t slot_mask; /* Bitmask of slots 0..9 updated by this TOUCH_FRAME */
    uint64_t timestamp_us;
    uint32_t key_code;  /* Linux KEY_* code for QIV_INPUT_KIND_KEY */
    int32_t  key_value; /* 0 = release, 1 = press, 2 = repeat */
    int32_t  scroll_x;  /* Horizontal wheel ticks for QIV_INPUT_KIND_SCROLL */
    int32_t  scroll_y;  /* Vertical wheel ticks for QIV_INPUT_KIND_SCROLL */
    struct QivTouchSlot slots[QIV_TOUCH_MAX_SLOTS];
};

/* 4096-byte control page at QIV_DEV_TOUCH aux_gpa */
struct QivTouchControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t h2g_ring_offset;
    uint32_t h2g_ring_size;
    uint32_t max_slots;
    uint32_t abs_max;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t host_irq_pending;
    uint32_t reserved0;
    uint64_t guest_events_processed;
    uint8_t  _pad[4048];
};

#ifdef __cplusplus
static_assert(sizeof(QivTouchSlot) == 16, "QivTouchSlot must be 16 bytes");
static_assert(sizeof(QivInputEvent) == 192, "QivInputEvent must be 192 bytes");
static_assert(sizeof(QivTouchControlPage) == 4096, "QivTouchControlPage must be 4096 bytes");
#else
_Static_assert(sizeof(struct QivTouchSlot) == 16, "QivTouchSlot must be 16 bytes");
_Static_assert(sizeof(struct QivInputEvent) == 192, "QivInputEvent must be 192 bytes");
_Static_assert(sizeof(struct QivTouchControlPage) == 4096, "QivTouchControlPage must be 4096 bytes");
#endif

#endif /* QIV_ABI_QIV_TOUCH_ABI_H */
