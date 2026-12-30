/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_VIDEO_SLOT_STATE_H
#define QIV_ABI_QIV_VIDEO_SLOT_STATE_H

#include "qiv_video_abi.h"

/* Pure C11/C++23/Linux-kernel state machines for /dev/qiv_video SG slot quarantine
 * and orphaned timed-out CREATE_SESSION reaping. Keeps guest DMA pages pinned and
 * prevents slot reuse until the host finishes the in-flight request (or device removal).
 */

#define QIV_VIDEO_SLOT_FREE         0u
#define QIV_VIDEO_SLOT_ACTIVE       1u
#define QIV_VIDEO_SLOT_QUARANTINED  2u

struct QivVideoSgSlotTracker {
    uint8_t  state[QIV_VIDEO_SG_SLOT_COUNT];
    uint64_t req_id[QIV_VIDEO_SG_SLOT_COUNT];
};

static inline void qiv_video_slot_tracker_init(struct QivVideoSgSlotTracker *t) {
    uint32_t i;
    for (i = 0u; i < QIV_VIDEO_SG_SLOT_COUNT; ++i) {
        t->state[i] = QIV_VIDEO_SLOT_FREE;
        t->req_id[i] = 0ULL;
    }
}

/* Acquires the first FREE SG slot (0..3) and marks it ACTIVE. Returns -1 if all slots
 * are currently active or quarantined waiting for a late host completion. */
static inline int qiv_video_slot_acquire(struct QivVideoSgSlotTracker *t, uint64_t req_id) {
    uint32_t i;
    for (i = 0u; i < QIV_VIDEO_SG_SLOT_COUNT; ++i) {
        if (t->state[i] == QIV_VIDEO_SLOT_FREE) {
            t->state[i] = QIV_VIDEO_SLOT_ACTIVE;
            t->req_id[i] = req_id;
            return (int)i;
        }
    }
    return -1;
}

static inline void qiv_video_slot_complete(struct QivVideoSgSlotTracker *t, int slot) {
    if (slot >= 0 && (uint32_t)slot < QIV_VIDEO_SG_SLOT_COUNT) {
        t->state[slot] = QIV_VIDEO_SLOT_FREE;
        t->req_id[slot] = 0ULL;
    }
}

static inline void qiv_video_slot_quarantine(
    struct QivVideoSgSlotTracker *t,
    int slot,
    uint64_t req_id) {
    if (slot >= 0 && (uint32_t)slot < QIV_VIDEO_SG_SLOT_COUNT) {
        t->state[slot] = QIV_VIDEO_SLOT_QUARANTINED;
        t->req_id[slot] = req_id;
    }
}

/* Matches a late host response against quarantined SG slots. When matched, marks the
 * slot FREE, stores its index in *out_slot, and returns 1 so the caller can safely free
 * the quarantined order-0 DMA pages. */
static inline int qiv_video_slot_reap_rsp(
    struct QivVideoSgSlotTracker *t,
    uint64_t rsp_req_id,
    int *out_slot) {
    uint32_t i;
    if (rsp_req_id == 0ULL) {
        return 0;
    }
    for (i = 0u; i < QIV_VIDEO_SG_SLOT_COUNT; ++i) {
        if (t->state[i] == QIV_VIDEO_SLOT_QUARANTINED && t->req_id[i] == rsp_req_id) {
            t->state[i] = QIV_VIDEO_SLOT_FREE;
            t->req_id[i] = 0ULL;
            if (out_slot) {
                *out_slot = (int)i;
            }
            return 1;
        }
    }
    return 0;
}

struct QivVideoOrphanCreateEntry {
    uint64_t req_id;
    uint32_t owner_uid;
    uint32_t owner_tgid;
    uint8_t  active;
};

struct QivVideoOrphanCreateTracker {
    struct QivVideoOrphanCreateEntry entries[QIV_VIDEO_MAX_SESSIONS];
};

static inline void qiv_video_orphan_tracker_init(struct QivVideoOrphanCreateTracker *t) {
    uint32_t i;
    for (i = 0u; i < QIV_VIDEO_MAX_SESSIONS; ++i) {
        t->entries[i].req_id = 0ULL;
        t->entries[i].owner_uid = 0u;
        t->entries[i].owner_tgid = 0u;
        t->entries[i].active = 0u;
    }
}

static inline int qiv_video_orphan_record(
    struct QivVideoOrphanCreateTracker *t,
    uint64_t req_id,
    uint32_t owner_uid,
    uint32_t owner_tgid) {
    uint32_t i;
    if (req_id == 0ULL) {
        return 0;
    }
    for (i = 0u; i < QIV_VIDEO_MAX_SESSIONS; ++i) {
        if (t->entries[i].active == 0u) {
            t->entries[i].req_id = req_id;
            t->entries[i].owner_uid = owner_uid;
            t->entries[i].owner_tgid = owner_tgid;
            t->entries[i].active = 1u;
            return 1;
        }
    }
    return 0;
}

static inline int qiv_video_orphan_reap(
    struct QivVideoOrphanCreateTracker *t,
    uint64_t rsp_req_id,
    uint32_t *out_uid,
    uint32_t *out_tgid) {
    uint32_t i;
    if (rsp_req_id == 0ULL) {
        return 0;
    }
    for (i = 0u; i < QIV_VIDEO_MAX_SESSIONS; ++i) {
        if (t->entries[i].active != 0u && t->entries[i].req_id == rsp_req_id) {
            if (out_uid) {
                *out_uid = t->entries[i].owner_uid;
            }
            if (out_tgid) {
                *out_tgid = t->entries[i].owner_tgid;
            }
            t->entries[i].req_id = 0ULL;
            t->entries[i].owner_uid = 0u;
            t->entries[i].owner_tgid = 0u;
            t->entries[i].active = 0u;
            return 1;
        }
    }
    return 0;
}

#endif /* QIV_ABI_QIV_VIDEO_SLOT_STATE_H */
