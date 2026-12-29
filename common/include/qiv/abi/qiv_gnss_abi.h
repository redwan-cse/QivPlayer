/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_GNSS_ABI_H
#define QIV_ABI_QIV_GNSS_ABI_H

#include <qiv/abi/qiv_bus_abi.h>

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_GNSS_MAGIC                  0x51474E53u /* "QGNS" */
#define QIV_GNSS_VERSION                1u
#define QIV_GNSS_RING_SIZE              4096u
#define QIV_GNSS_AUX_SIZE               4096u

#define QIV_GNSS_MIN_INTERVAL_MS        200u
#define QIV_GNSS_MAX_INTERVAL_MS        60000u
#define QIV_GNSS_DEFAULT_INTERVAL_MS    1000u

#define QIV_GNSS_STATE_STOPPED          0u
#define QIV_GNSS_STATE_RUNNING          1u

#define QIV_GNSS_FIX_VALID                      (1u << 0)
#define QIV_GNSS_FIX_HAS_LAT_LONG               (1u << 1)
#define QIV_GNSS_FIX_HAS_ALTITUDE               (1u << 2)
#define QIV_GNSS_FIX_HAS_SPEED                  (1u << 3)
#define QIV_GNSS_FIX_HAS_BEARING                (1u << 4)
#define QIV_GNSS_FIX_HAS_HORIZONTAL_ACCURACY    (1u << 5)
#define QIV_GNSS_FIX_HAS_VERTICAL_ACCURACY      (1u << 6)
#define QIV_GNSS_FIX_HAS_SPEED_ACCURACY         (1u << 7)
#define QIV_GNSS_FIX_HAS_BEARING_ACCURACY       (1u << 8)

#define QIV_GNSS_IOC_START              0x51470001u
#define QIV_GNSS_IOC_STOP               0x51470002u
#define QIV_GNSS_IOC_GET_FIX            0x51470003u
#define QIV_GNSS_IOC_WAIT_FIX           0x51470004u

struct QivGnssStartParams {
    uint32_t min_interval_ms;
    uint32_t recurrence;
    uint32_t preferred_accuracy_m;
    uint32_t reserved0;
};

struct QivGnssFix {
    uint32_t fix_seq;
    uint32_t flags;
    double   latitude_deg;
    double   longitude_deg;
    double   altitude_m;
    float    speed_mps;
    float    bearing_deg;
    float    horizontal_accuracy_m;
    float    vertical_accuracy_m;
    float    speed_accuracy_mps;
    float    bearing_accuracy_deg;
    int64_t  utc_timestamp_ms;
    uint64_t host_monotonic_ns;
    uint32_t sv_used_count;
    uint32_t reserved0;
};

struct QivGnssWaitReq {
    uint32_t last_seq;
    uint32_t timeout_ms;
    struct QivGnssFix out_fix;
};

/* 4096-byte control page at QIV_DEV_GNSS aux_gpa (seqlock protected by fix_seq). */
struct QivGnssControlPage {
    uint32_t magic;
    uint32_t version;
    uint32_t stream_state;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t req_min_interval_ms;
    uint32_t fix_seq; /* Even = consistent snapshot; odd = host write in progress */
    uint32_t reserved0;
    struct QivGnssFix latest_fix;
    uint8_t  _pad[3984];
};

#ifdef __cplusplus
static_assert(sizeof(QivGnssStartParams) == 16, "QivGnssStartParams must be 16 bytes");
static_assert(sizeof(QivGnssFix) == 80, "QivGnssFix must be 80 bytes");
static_assert(sizeof(QivGnssWaitReq) == 88, "QivGnssWaitReq must be 88 bytes");
static_assert(sizeof(QivGnssControlPage) == 4096, "QivGnssControlPage must be 4096 bytes");
#else
_Static_assert(sizeof(struct QivGnssStartParams) == 16, "QivGnssStartParams must be 16 bytes");
_Static_assert(sizeof(struct QivGnssFix) == 80, "QivGnssFix must be 80 bytes");
_Static_assert(sizeof(struct QivGnssWaitReq) == 88, "QivGnssWaitReq must be 88 bytes");
_Static_assert(sizeof(struct QivGnssControlPage) == 4096, "QivGnssControlPage must be 4096 bytes");
#endif

#endif /* QIV_ABI_QIV_GNSS_ABI_H */
