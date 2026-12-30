#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_balloon_abi.h>
#include <qiv/abi/qiv_blk_abi.h>
#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include <qiv/abi/qiv_gnss_abi.h>
#include <qiv/abi/qiv_net_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/abi/qiv_touch_abi.h>
#include <qiv/abi/qiv_video_abi.h>
#include <qiv/abi/qiv_video_slot_state.h>

#include <stddef.h>

_Static_assert(sizeof(struct QivRingHeader) == 192, "QivRingHeader must be 192 bytes in C11");
_Static_assert(offsetof(struct QivRingHeader, write_idx) == 64, "write_idx must be at offset 64");
_Static_assert(offsetof(struct QivRingHeader, read_idx) == 128, "read_idx must be at offset 128");
_Static_assert(offsetof(struct QivRingHeader, host_sleeping) == 132, "host_sleeping must be at offset 132");
_Static_assert(QIV_RING_MAGIC == 0x51495652u, "QIV_RING_MAGIC mismatch");
_Static_assert(QIV_BUS_MAGIC == 0x51495642u, "QIV_BUS_MAGIC mismatch");
_Static_assert(sizeof(struct QivBlkConfig) == 64, "QivBlkConfig must be 64 bytes in C11");
_Static_assert(sizeof(struct QivBlkRequest) == 64, "QivBlkRequest must be 64 bytes in C11");
_Static_assert(sizeof(struct QivBlkCompletion) == 32, "QivBlkCompletion must be 32 bytes in C11");
_Static_assert(QIV_BLK_FLAG_DISCARD == (1u << 2), "QIV_BLK_FLAG_DISCARD must be bit 2");
_Static_assert(QIV_BLK_OP_DISCARD == 3, "QIV_BLK_OP_DISCARD must be 3");
_Static_assert(sizeof(struct QivAdbControlPage) == 64, "QivAdbControlPage must be 64 bytes in C11");
_Static_assert(sizeof(struct QivAdbMessageHeader) == 24, "QivAdbMessageHeader must be 24 bytes in C11");
_Static_assert(QIV_ADB_MAX_PAYLOAD == (1024u * 1024u), "QIV_ADB_MAX_PAYLOAD must be 1 MiB");
_Static_assert(QIV_ASG_MAGIC == 0x47534151u, "QIV_ASG_MAGIC mismatch");
_Static_assert(QIV_ASG_VERSION == 2u, "QIV_ASG_VERSION must be 2");
_Static_assert(QIV_ASG_CTRL_ABORT_CREATE == 3u, "QIV_ASG_CTRL_ABORT_CREATE must be 3");
_Static_assert(QIV_ASG_CTRL_QUERY_MEMTRACK == 4u, "QIV_ASG_CTRL_QUERY_MEMTRACK must be 4");
_Static_assert(sizeof(struct QivAsgControlPage) == 4096, "QivAsgControlPage must be 4096 bytes in C11");
_Static_assert(sizeof(struct QivAsgVblankTelemetry) == 64, "QivAsgVblankTelemetry must be 64 bytes in C11");
_Static_assert(offsetof(struct QivAsgControlPage, vblank) == 320, "vblank must be cache-line aligned at 320");
_Static_assert(offsetof(struct QivAsgControlPage, sync_done_head) == 384, "sync_done_head must be cache-line aligned at 384");
_Static_assert(offsetof(struct QivAsgControlPage, sync_reset_epoch) == 388, "sync_reset_epoch must be at 388");
_Static_assert(offsetof(struct QivAsgControlPage, sync_done_ids) == 392, "sync_done_ids must be at 392");
_Static_assert(sizeof(struct QivAsgSyncFenceIoctl) == 16, "QivAsgSyncFenceIoctl must be 16 bytes in C11");
_Static_assert(sizeof(struct QivAsgMemtrackIoctl) == 24, "QivAsgMemtrackIoctl must be 24 bytes in C11");
_Static_assert(sizeof(struct QivAsgContextHeader) == 4096, "QivAsgContextHeader must be 4096 bytes in C11");
_Static_assert(sizeof(struct QivAsgCtrlReq) == 64, "QivAsgCtrlReq must be 64 bytes in C11");
_Static_assert(sizeof(struct QivAsgCtrlRsp) == 64, "QivAsgCtrlRsp must be 64 bytes in C11");
_Static_assert(sizeof(struct QivAsgCreateCtxIoctl) == 32, "QivAsgCreateCtxIoctl must be 32 bytes in C11");
_Static_assert((uint64_t)QIV_ASG_MAX_CONTEXTS * QIV_ASG_SLOT_SIZE == QIV_GPA_ASG_SIZE,
               "ASG contexts must tile the 512 MiB aperture exactly");
_Static_assert(QIV_ASG_FROM_HOST_OFFSET + QIV_ASG_FROM_HOST_REGION_SIZE <= QIV_ASG_SLOT_SIZE,
               "ASG rings must fit inside 4 MiB slot");
_Static_assert(QIV_BALLOON_MAGIC == 0x5142414Cu, "QIV_BALLOON_MAGIC mismatch");
_Static_assert(sizeof(struct QivBalloonControlPage) == 4096, "QivBalloonControlPage must be 4096 bytes in C11");
_Static_assert(sizeof(struct QivBalloonReq) == 64, "QivBalloonReq must be 64 bytes in C11");
_Static_assert(sizeof(struct QivBalloonRsp) == 64, "QivBalloonRsp must be 64 bytes in C11");
_Static_assert(QIV_BALLOON_RING_TOTAL_SIZE == 65536u, "QivBalloon ring total size must be 64 KiB");
_Static_assert(QIV_TOUCH_MAGIC == 0x51544348u, "QIV_TOUCH_MAGIC mismatch");
_Static_assert(QIV_TOUCH_MAX_SLOTS == 10u, "QIV_TOUCH_MAX_SLOTS must be 10");
_Static_assert(QIV_TOUCH_ABS_MAX == 32767u, "QIV_TOUCH_ABS_MAX must be 32767");
_Static_assert(sizeof(struct QivTouchSlot) == 16, "QivTouchSlot must be 16 bytes in C11");
_Static_assert(sizeof(struct QivInputEvent) == 192, "QivInputEvent must be 192 bytes in C11");
_Static_assert(sizeof(struct QivTouchControlPage) == 4096, "QivTouchControlPage must be 4096 bytes in C11");
_Static_assert(QIV_TOUCH_RING_TOTAL_SIZE == 65536u, "QivTouch ring total size must be 64 KiB");
_Static_assert(QIV_AUDIO_MAGIC == 0x51415544u, "QIV_AUDIO_MAGIC mismatch");
_Static_assert(QIV_AUDIO_VERSION == 1u, "QIV_AUDIO_VERSION must remain 1");
_Static_assert(sizeof(struct QivAudioControlPage) == 4096, "QivAudioControlPage must be 4096 bytes in C11");
_Static_assert(offsetof(struct QivAudioControlPage, features) == 64, "features must start at offset 64");
_Static_assert(QIV_AUDIO_G2H_OFFSET == 0x0000u, "QivAudio g2h ring must start at 0x0000");
_Static_assert(QIV_AUDIO_H2G_OFFSET == 0x8000u, "QivAudio h2g ring must start at 0x8000");
_Static_assert(QIV_AUDIO_H2G_RING_CAPACITY == 16384u, "QivAudio h2g ring capacity must be 16 KiB");
_Static_assert(QIV_AUDIO_RING_TOTAL_SIZE == 65536u, "QivAudio ring total size must be 64 KiB");
_Static_assert(QIV_NET_MAGIC == 0x514E4554u, "QIV_NET_MAGIC mismatch");
_Static_assert(sizeof(struct QivNetFrameHeader) == 8, "QivNetFrameHeader must be 8 bytes in C11");
_Static_assert(sizeof(struct QivNetControlPage) == 4096, "QivNetControlPage must be 4096 bytes in C11");
_Static_assert(QIV_NET_RING_TOTAL_SIZE == 524288u, "QivNet ring total size must be 512 KiB");
_Static_assert(QIV_DEV_CAMERA == 7, "QIV_DEV_CAMERA must be 7");
_Static_assert(QIV_CAMERA_MAGIC == 0x5143414Du, "QIV_CAMERA_MAGIC mismatch");
_Static_assert(sizeof(struct QivCameraStartParams) == 16, "QivCameraStartParams must be 16 bytes in C11");
_Static_assert(sizeof(struct QivCameraFrameInfo) == 40, "QivCameraFrameInfo must be 40 bytes in C11");
_Static_assert(sizeof(struct QivCameraControlPage) == 4096, "QivCameraControlPage must be 4096 bytes in C11");
_Static_assert((QIV_CAMERA_SLOT_SIZE % 4096u) == 0u, "QIV_CAMERA_SLOT_SIZE must be 4 KiB aligned");
_Static_assert(QIV_DEV_GNSS == 8, "QIV_DEV_GNSS must be 8");
_Static_assert(QIV_GNSS_MAGIC == 0x51474E53u, "QIV_GNSS_MAGIC mismatch");
_Static_assert(sizeof(struct QivGnssStartParams) == 16, "QivGnssStartParams must be 16 bytes in C11");
_Static_assert(sizeof(struct QivGnssFix) == 80, "QivGnssFix must be 80 bytes in C11");
_Static_assert(sizeof(struct QivGnssWaitReq) == 88, "QivGnssWaitReq must be 88 bytes in C11");
_Static_assert(sizeof(struct QivGnssControlPage) == 4096, "QivGnssControlPage must be 4096 bytes in C11");
_Static_assert(QIV_DEV_VIDEO == 9, "QIV_DEV_VIDEO must be 9");
_Static_assert(QIV_VIDEO_MAGIC == 0x51564944u, "QIV_VIDEO_MAGIC mismatch");
_Static_assert(QIV_VIDEO_VERSION == 1u, "QIV_VIDEO_VERSION must be 1");
_Static_assert(sizeof(struct QivVideoCaps) == 64, "QivVideoCaps must be 64 bytes in C11");
_Static_assert(sizeof(struct QivVideoControlPage) == 4096, "QivVideoControlPage must be 4096 bytes in C11");
_Static_assert(sizeof(struct QivVideoReq) == 128, "QivVideoReq must be 128 bytes in C11");
_Static_assert(sizeof(struct QivVideoRsp) == 64, "QivVideoRsp must be 64 bytes in C11");
_Static_assert(QIV_VIDEO_RING_TOTAL_SIZE == 0x30000u, "QivVideo ring total size must be 192 KiB");

int qiv_abi_c11_compat_check(void) {
    return (int)QIV_DEV_NET;
}
