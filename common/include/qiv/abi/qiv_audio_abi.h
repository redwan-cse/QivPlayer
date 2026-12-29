/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_AUDIO_ABI_H
#define QIV_ABI_QIV_AUDIO_ABI_H

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_AUDIO_MAGIC           0x51415544u /* "QAUD" */
#define QIV_AUDIO_VERSION         1u
#define QIV_AUDIO_SAMPLE_RATE     48000u
#define QIV_AUDIO_CHANNELS        2u
#define QIV_AUDIO_BYTES_PER_FRAME 4u /* Stereo S16_LE */

#define QIV_AUDIO_FMT_S16_LE      1u
#define QIV_AUDIO_FMT_F32_LE      2u

#define QIV_AUDIO_STATE_STOPPED   0u
#define QIV_AUDIO_STATE_RUNNING   1u

/* 64 KiB QivBus ring shmem layout (backward compatible with legacy 32 KiB playback-only):
 *   0x0000..0x40BF: guest -> host PCM SPSC playback ring (192B hdr + 16384B data)
 *   0x8000..0xC0BF: host -> guest PCM SPSC capture ring  (192B hdr + 16384B data)
 */
#define QIV_AUDIO_RING_CAPACITY       16384u
#define QIV_AUDIO_G2H_OFFSET          0x0000u
#define QIV_AUDIO_H2G_OFFSET          0x8000u
#define QIV_AUDIO_H2G_RING_CAPACITY   16384u
#define QIV_AUDIO_RING_TOTAL_SIZE     65536u
#define QIV_AUDIO_AUX_SIZE            4096u

#define QIV_AUDIO_FEAT_CAPTURE        (1u << 0)

#define QIV_AUDIO_IOC_START           0x51410001u
#define QIV_AUDIO_IOC_STOP            0x51410002u
#define QIV_AUDIO_IOC_DRAIN           0x51410003u
#define QIV_AUDIO_IOC_CAPTURE_START   0x51410004u
#define QIV_AUDIO_IOC_CAPTURE_STOP    0x51410005u
#define QIV_AUDIO_IOC_GET_PERIOD      0x51410006u

/* 4096-byte control page at QIV_DEV_AUDIO aux_gpa */
struct QivAudioControlPage {
    /* Bytes 0..63: immutable v1 playback header */
    uint32_t magic;
    uint32_t version;
    uint32_t g2h_ring_offset;
    uint32_t g2h_ring_size;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t format;
    uint32_t period_frames;
    uint32_t stream_state;
    uint32_t host_ready;
    uint32_t guest_ready;
    uint32_t reserved0;
    uint64_t frames_played;
    uint64_t underrun_count;
    /* Bytes 64..111: additive v1 bidirectional capture extension (Phase 7B.3) */
    uint32_t features;
    uint32_t h2g_ring_offset;
    uint32_t h2g_ring_size;
    uint32_t capture_state;
    uint32_t capture_sample_rate;
    uint32_t capture_channels;
    uint32_t capture_format;
    uint32_t capture_period_frames;
    uint64_t frames_captured;
    uint64_t capture_overruns;
    uint8_t  _pad[3984];
};

#ifdef __cplusplus
static_assert(sizeof(QivAudioControlPage) == 4096, "QivAudioControlPage must be 4096 bytes");
#else
_Static_assert(sizeof(struct QivAudioControlPage) == 4096, "QivAudioControlPage must be 4096 bytes");
#endif

#endif /* QIV_ABI_QIV_AUDIO_ABI_H */
