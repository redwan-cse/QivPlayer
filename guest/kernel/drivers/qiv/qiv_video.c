// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/wait.h>

#include <qiv/abi/qiv_video_abi.h>
#include <qiv/abi/qiv_video_slot_state.h>

#define QIV_VIDEO_RPC_TIMEOUT_MS      5000u
#define QIV_VIDEO_RELEASE_TIMEOUT_MS  2000u

struct qiv_video_slot_pages {
	struct page **pages;
	u32 page_count;
};

struct qiv_video_pending_destroy {
	u32 session_id;
	u32 owner_uid;
	u32 owner_tgid;
};

struct qiv_video_dev {
	struct kref refcount;
	struct qiv_device *qdev;
	struct miscdevice misc;
	void *ring_mem;
	struct QivVideoControlPage *ctrl;
	struct qiv_ring_view req_ring;
	struct qiv_ring_view rsp_ring;
	struct mutex rpc_lock;
	struct QivVideoSgSlotTracker slot_tracker;
	struct qiv_video_slot_pages slot_pages[QIV_VIDEO_SG_SLOT_COUNT];
	struct QivVideoOrphanCreateTracker orphan_creates;
	struct qiv_video_pending_destroy pending_destroys[QIV_VIDEO_MAX_SESSIONS];
	u32 pending_destroy_count;
	atomic64_t next_req_id;
	wait_queue_head_t rsp_wq;
	atomic_t removing;
};

struct qiv_video_fh_session {
	u32 session_id;
	u32 owner_uid;
	u32 owner_tgid;
};

struct qiv_video_fh {
	struct qiv_video_dev *vdev;
	struct mutex lock;
	struct qiv_video_fh_session sessions[QIV_VIDEO_MAX_SESSIONS];
	u32 session_count;
};

static DEFINE_SPINLOCK(g_qiv_video_lock);
static struct qiv_video_dev *g_qiv_video;

static void qiv_video_free_pages(struct page **pages, u32 count)
{
	u32 i;

	if (!pages)
		return;
	for (i = 0u; i < count; ++i) {
		if (pages[i])
			__free_page(pages[i]);
	}
	kvfree(pages);
}

static void qiv_video_dev_release(struct kref *ref)
{
	struct qiv_video_dev *vdev = container_of(ref, struct qiv_video_dev, refcount);
	u32 i;

	/* Safe to release any quarantined DMA pages now: device is removed and all fds closed. */
	for (i = 0u; i < QIV_VIDEO_SG_SLOT_COUNT; ++i) {
		if (vdev->slot_pages[i].pages) {
			qiv_video_free_pages(vdev->slot_pages[i].pages, vdev->slot_pages[i].page_count);
			vdev->slot_pages[i].pages = NULL;
			vdev->slot_pages[i].page_count = 0u;
		}
	}
	if (vdev->ctrl)
		memunmap(vdev->ctrl);
	if (vdev->ring_mem)
		memunmap(vdev->ring_mem);
	kfree(vdev);
}

static irqreturn_t qiv_video_irq(int irq, void *dev_id)
{
	struct qiv_video_dev *vdev = dev_id;

	if (vdev && vdev->ctrl) {
		(void)xchg(&vdev->ctrl->irq_pending, 0u);
		wake_up_all(&vdev->rsp_wq);
	}
	return IRQ_HANDLED;
}

static void qiv_video_reap_stale_rsp_locked(struct qiv_video_dev *vdev,
					    const struct QivVideoRsp *rsp)
{
	int reaped_slot = -1;
	u32 owner_uid = 0u;
	u32 owner_tgid = 0u;

	if (qiv_video_slot_reap_rsp(&vdev->slot_tracker, rsp->req_id, &reaped_slot) != 0 &&
	    reaped_slot >= 0 && reaped_slot < (int)QIV_VIDEO_SG_SLOT_COUNT) {
		qiv_video_free_pages(vdev->slot_pages[reaped_slot].pages,
				     vdev->slot_pages[reaped_slot].page_count);
		vdev->slot_pages[reaped_slot].pages = NULL;
		vdev->slot_pages[reaped_slot].page_count = 0u;
	}

	if (qiv_video_orphan_reap(&vdev->orphan_creates, rsp->req_id, &owner_uid, &owner_tgid) != 0 &&
	    rsp->status == QIV_VIDEO_STATUS_OK && rsp->session_id != 0u &&
	    vdev->pending_destroy_count < QIV_VIDEO_MAX_SESSIONS) {
		u32 idx = vdev->pending_destroy_count++;

		vdev->pending_destroys[idx].session_id = rsp->session_id;
		vdev->pending_destroys[idx].owner_uid = owner_uid;
		vdev->pending_destroys[idx].owner_tgid = owner_tgid;
	}
}

static void qiv_video_drain_ready_stale_locked(struct qiv_video_dev *vdev)
{
	struct QivVideoRsp stale;

	while (qiv_ring_readable(&vdev->rsp_ring) >= sizeof(stale)) {
		if (qiv_ring_pop(&vdev->rsp_ring, &stale, sizeof(stale)) != sizeof(stale))
			break;
		qiv_video_reap_stale_rsp_locked(vdev, &stale);
	}
}

static int qiv_video_drain_rsp_uninterruptible_locked(struct qiv_video_dev *vdev,
						      u64 target_req_id,
						      struct QivVideoRsp *rsp,
						      unsigned int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);

	for (;;) {
		unsigned long rem = time_after(deadline, jiffies) ? (deadline - jiffies) : 0;
		long wrc;

		if (rem == 0)
			return -ETIMEDOUT;

		wrc = wait_event_timeout(
			vdev->rsp_wq,
			atomic_read(&vdev->removing) ||
			qiv_ring_readable(&vdev->rsp_ring) >= sizeof(*rsp),
			rem);
		if (atomic_read(&vdev->removing))
			return -ENODEV;
		if (wrc == 0 && qiv_ring_readable(&vdev->rsp_ring) < sizeof(*rsp))
			return -ETIMEDOUT;

		if (qiv_ring_pop(&vdev->rsp_ring, rsp, sizeof(*rsp)) != sizeof(*rsp))
			return -EIO;
		if (rsp->req_id == target_req_id)
			return 0;
		qiv_video_reap_stale_rsp_locked(vdev, rsp);
	}
}

static int qiv_video_rpc_locked(struct qiv_video_dev *vdev,
				struct QivVideoReq *req,
				struct QivVideoRsp *rsp,
				bool interruptible,
				bool *out_got_rsp)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(QIV_VIDEO_RPC_TIMEOUT_MS);
	bool should_ring = false;
	long wrc;

	if (out_got_rsp)
		*out_got_rsp = false;
	if (atomic_read(&vdev->removing))
		return -ENODEV;

	/* Reap any late completions already sitting in rsp_ring before issuing a new RPC. */
	qiv_video_drain_ready_stale_locked(vdev);

	memset(rsp, 0, sizeof(*rsp));
	req->req_id = (u64)atomic64_inc_return(&vdev->next_req_id);
	smp_wmb();
	if (!qiv_ring_push(&vdev->req_ring, req, sizeof(*req), &should_ring))
		return -EAGAIN;

	qiv_bus_ring_doorbell(vdev->qdev);

	if (!interruptible) {
		int drc = qiv_video_drain_rsp_uninterruptible_locked(
			vdev, req->req_id, rsp, QIV_VIDEO_RELEASE_TIMEOUT_MS);
		if (drc == 0 && out_got_rsp)
			*out_got_rsp = true;
		return drc;
	}

	for (;;) {
		unsigned long rem = time_after(deadline, jiffies) ? (deadline - jiffies) : 0;

		if (rem == 0)
			return -ETIMEDOUT;

		wrc = wait_event_interruptible_timeout(
			vdev->rsp_wq,
			atomic_read(&vdev->removing) ||
			qiv_ring_readable(&vdev->rsp_ring) >= sizeof(*rsp),
			rem);
		if (wrc < 0) {
			/* Wait briefly for host DMA/completion before deciding whether to quarantine. */
			if (qiv_video_drain_rsp_uninterruptible_locked(
				    vdev, req->req_id, rsp, QIV_VIDEO_RELEASE_TIMEOUT_MS) == 0) {
				if (out_got_rsp)
					*out_got_rsp = true;
			}
			return (int)wrc;
		}
		if (atomic_read(&vdev->removing))
			return -ENODEV;
		if (wrc == 0 && qiv_ring_readable(&vdev->rsp_ring) < sizeof(*rsp))
			return -ETIMEDOUT;
		if (qiv_ring_pop(&vdev->rsp_ring, rsp, sizeof(*rsp)) != sizeof(*rsp))
			return -EIO;
		if (rsp->req_id == req->req_id) {
			if (out_got_rsp)
				*out_got_rsp = true;
			return 0;
		}
		qiv_video_reap_stale_rsp_locked(vdev, rsp);
	}
}

static void qiv_video_flush_pending_destroys(struct qiv_video_dev *vdev)
{
	struct qiv_video_pending_destroy local[QIV_VIDEO_MAX_SESSIONS];
	u32 count = 0u;
	u32 i;

	if (!vdev || atomic_read(&vdev->removing))
		return;

	mutex_lock(&vdev->rpc_lock);
	qiv_video_drain_ready_stale_locked(vdev);
	count = min_t(u32, vdev->pending_destroy_count, QIV_VIDEO_MAX_SESSIONS);
	for (i = 0u; i < count; ++i)
		local[i] = vdev->pending_destroys[i];
	vdev->pending_destroy_count = 0u;
	for (i = 0u; i < count; ++i) {
		struct QivVideoReq req;
		struct QivVideoRsp rsp;
		bool got_rsp = false;

		memset(&req, 0, sizeof(req));
		req.opcode = QIV_VIDEO_OP_DESTROY_SESSION;
		req.session_id = local[i].session_id;
		req.caller_uid = local[i].owner_uid;
		req.caller_tgid = local[i].owner_tgid;
		(void)qiv_video_rpc_locked(vdev, &req, &rsp, false, &got_rsp);
	}
	mutex_unlock(&vdev->rpc_lock);
}

static void qiv_video_destroy_session_host(struct qiv_video_dev *vdev,
					   u32 session_id,
					   u32 owner_uid,
					   u32 owner_tgid)
{
	struct QivVideoReq req;
	struct QivVideoRsp rsp;
	bool got_rsp = false;

	memset(&req, 0, sizeof(req));
	req.opcode = QIV_VIDEO_OP_DESTROY_SESSION;
	req.session_id = session_id;
	req.caller_uid = owner_uid;
	req.caller_tgid = owner_tgid;

	mutex_lock(&vdev->rpc_lock);
	(void)qiv_video_rpc_locked(vdev, &req, &rsp, false, &got_rsp);
	mutex_unlock(&vdev->rpc_lock);

	qiv_video_flush_pending_destroys(vdev);
}

static bool qiv_video_fh_owns_session_locked(const struct qiv_video_fh *fh, u32 session_id)
{
	u32 i;

	if (session_id == 0u)
		return false;
	for (i = 0u; i < fh->session_count; ++i) {
		if (fh->sessions[i].session_id == session_id)
			return true;
	}
	return false;
}

static bool qiv_video_fh_add_session_locked(struct qiv_video_fh *fh,
					    u32 session_id,
					    u32 owner_uid,
					    u32 owner_tgid)
{
	u32 idx;

	if (session_id == 0u || fh->session_count >= QIV_VIDEO_MAX_SESSIONS)
		return false;
	idx = fh->session_count++;
	fh->sessions[idx].session_id = session_id;
	fh->sessions[idx].owner_uid = owner_uid;
	fh->sessions[idx].owner_tgid = owner_tgid;
	return true;
}

static bool qiv_video_fh_remove_session_locked(struct qiv_video_fh *fh,
					       u32 session_id,
					       struct qiv_video_fh_session *out_removed)
{
	u32 i;

	for (i = 0u; i < fh->session_count; ++i) {
		if (fh->sessions[i].session_id == session_id) {
			if (out_removed)
				*out_removed = fh->sessions[i];
			fh->sessions[i] = fh->sessions[fh->session_count - 1u];
			memset(&fh->sessions[fh->session_count - 1u], 0,
			       sizeof(fh->sessions[0]));
			--fh->session_count;
			return true;
		}
	}
	return false;
}

static struct page **qiv_video_alloc_pages(u32 count)
{
	struct page **pages;
	u32 i;

	if (count == 0u || count > QIV_VIDEO_MAX_SG_PAGES)
		return NULL;

	pages = kvcalloc(count, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;

	for (i = 0u; i < count; ++i) {
		pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!pages[i]) {
			qiv_video_free_pages(pages, i);
			return NULL;
		}
	}
	return pages;
}

static int qiv_video_copy_from_user_pages(struct page **pages, u32 page_count,
					  const void __user *src, u32 len)
{
	u32 offset = 0u;
	u32 i;

	for (i = 0u; i < page_count && offset < len; ++i) {
		u32 chunk = min_t(u32, PAGE_SIZE, len - offset);
		void *kaddr = kmap_local_page(pages[i]);
		unsigned long not_copied = copy_from_user(kaddr, (const char __user *)src + offset, chunk);

		kunmap_local(kaddr);
		if (not_copied != 0ul)
			return -EFAULT;
		offset += chunk;
	}
	return 0;
}

static int qiv_video_copy_to_user_pages(struct page **pages, u32 page_count,
					void __user *dst, u32 len)
{
	u32 offset = 0u;
	u32 i;

	for (i = 0u; i < page_count && offset < len; ++i) {
		u32 chunk = min_t(u32, PAGE_SIZE, len - offset);
		void *kaddr = kmap_local_page(pages[i]);
		unsigned long not_copied = copy_to_user((char __user *)dst + offset, kaddr, chunk);

		kunmap_local(kaddr);
		if (not_copied != 0ul)
			return -EFAULT;
		offset += chunk;
	}
	return 0;
}

static int qiv_video_open(struct inode *inode, struct file *filp)
{
	struct qiv_video_dev *vdev = NULL;
	struct qiv_video_fh *fh;
	unsigned long flags;

	spin_lock_irqsave(&g_qiv_video_lock, flags);
	if (g_qiv_video && !atomic_read(&g_qiv_video->removing) &&
	    kref_get_unless_zero(&g_qiv_video->refcount))
		vdev = g_qiv_video;
	spin_unlock_irqrestore(&g_qiv_video_lock, flags);

	if (!vdev)
		return -ENODEV;

	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh) {
		kref_put(&vdev->refcount, qiv_video_dev_release);
		return -ENOMEM;
	}

	fh->vdev = vdev;
	mutex_init(&fh->lock);
	filp->private_data = fh;
	return 0;
}

static int qiv_video_release(struct inode *inode, struct file *filp)
{
	struct qiv_video_fh *fh = filp->private_data;
	struct qiv_video_dev *vdev;
	struct qiv_video_fh_session to_destroy[QIV_VIDEO_MAX_SESSIONS];
	u32 count = 0u;
	u32 i;

	if (!fh)
		return 0;
	vdev = fh->vdev;

	mutex_lock(&fh->lock);
	count = min_t(u32, fh->session_count, QIV_VIDEO_MAX_SESSIONS);
	for (i = 0u; i < count; ++i)
		to_destroy[i] = fh->sessions[i];
	fh->session_count = 0u;
	mutex_unlock(&fh->lock);

	if (vdev && !atomic_read(&vdev->removing)) {
		for (i = 0u; i < count; ++i)
			qiv_video_destroy_session_host(vdev,
						       to_destroy[i].session_id,
						       to_destroy[i].owner_uid,
						       to_destroy[i].owner_tgid);
		qiv_video_flush_pending_destroys(vdev);
	}

	filp->private_data = NULL;
	kfree(fh);
	if (vdev)
		kref_put(&vdev->refcount, qiv_video_dev_release);
	return 0;
}

static long qiv_video_handle_submit(struct qiv_video_fh *fh,
				    u32 forced_opcode,
				    void __user *argp)
{
	struct qiv_video_dev *vdev = fh->vdev;
	struct QivVideoSubmitIoctl uarg;
	struct QivVideoReq req;
	struct QivVideoRsp rsp;
	struct page **pages = NULL;
	u32 max_in;
	u32 max_out;
	u32 transfer_bytes;
	u32 page_count = 0u;
	int sg_slot = -1;
	bool owns;
	bool got_rsp = false;
	bool quarantined = false;
	int ret;

	if (copy_from_user(&uarg, argp, sizeof(uarg)))
		return -EFAULT;

	if (forced_opcode != 0u)
		uarg.opcode = forced_opcode;

	if (uarg.opcode != QIV_VIDEO_OP_SUBMIT_DECODE &&
	    uarg.opcode != QIV_VIDEO_OP_SUBMIT_ENCODE &&
	    uarg.opcode != QIV_VIDEO_OP_CONFIGURE &&
	    uarg.opcode != QIV_VIDEO_OP_FLUSH &&
	    uarg.opcode != QIV_VIDEO_OP_DRAIN)
		return -EINVAL;

	mutex_lock(&fh->lock);
	owns = qiv_video_fh_owns_session_locked(fh, uarg.session_id);
	mutex_unlock(&fh->lock);
	if (!owns)
		return -EACCES;

	max_in = (uarg.opcode == QIV_VIDEO_OP_SUBMIT_ENCODE &&
		  (uarg.flags & QIV_VIDEO_FLAG_CPU_YUV_IN))
			 ? QIV_VIDEO_MAX_RAW_YUV_BYTES
			 : QIV_VIDEO_MAX_COMPRESSED_BYTES;
	max_out = ((uarg.opcode == QIV_VIDEO_OP_SUBMIT_DECODE ||
		    uarg.opcode == QIV_VIDEO_OP_DRAIN) &&
		   (uarg.flags & QIV_VIDEO_FLAG_CPU_YUV_OUT))
			  ? QIV_VIDEO_MAX_RAW_YUV_BYTES
			  : QIV_VIDEO_MAX_COMPRESSED_BYTES;

	if (uarg.in_bytes > max_in || uarg.out_capacity_bytes > max_out)
		return -EINVAL;
	if (uarg.in_bytes > 0u && uarg.in_user_ptr == 0ULL)
		return -EINVAL;
	if (uarg.out_capacity_bytes > 0u && uarg.out_user_ptr == 0ULL)
		return -EINVAL;

	transfer_bytes = max_t(u32, uarg.in_bytes, uarg.out_capacity_bytes);
	if (transfer_bytes > 0u) {
		page_count = DIV_ROUND_UP(transfer_bytes, PAGE_SIZE);
		if (page_count == 0u || page_count > QIV_VIDEO_MAX_SG_PAGES)
			return -EINVAL;
		pages = qiv_video_alloc_pages(page_count);
		if (!pages)
			return -ENOMEM;
		if (uarg.in_bytes > 0u) {
			ret = qiv_video_copy_from_user_pages(
				pages, page_count,
				(const void __user *)(uintptr_t)uarg.in_user_ptr,
				uarg.in_bytes);
			if (ret) {
				qiv_video_free_pages(pages, page_count);
				return ret;
			}
		}
	}

	memset(&req, 0, sizeof(req));
	req.opcode = uarg.opcode;
	req.flags = uarg.flags;
	req.session_id = uarg.session_id;
	req.caller_uid = (u32)from_kuid(&init_user_ns, current_euid());
	req.caller_tgid = (u32)task_tgid_nr(current);
	req.color_buffer_id = uarg.color_buffer_id;
	memcpy(req.cb_token, uarg.cb_token, sizeof(req.cb_token));
	req.sg_page_count = page_count;
	req.payload_bytes = uarg.in_bytes;
	req.out_capacity_bytes = uarg.out_capacity_bytes;
	req.pts_us = uarg.pts_us;
	req.width = uarg.width;
	req.height = uarg.height;
	req.bitrate_bps = uarg.bitrate_bps;
	req.fps = uarg.fps;
	req.intra_period = uarg.intra_period;
	req.color_aspect = uarg.color_aspect;

	mutex_lock(&vdev->rpc_lock);
	qiv_video_drain_ready_stale_locked(vdev);

	if (page_count > 0u) {
		u64 *sg_slot_ptr;
		u32 i;

		sg_slot = qiv_video_slot_acquire(&vdev->slot_tracker, 0ULL);
		if (sg_slot < 0) {
			mutex_unlock(&vdev->rpc_lock);
			qiv_video_free_pages(pages, page_count);
			return -EBUSY;
		}
		req.sg_slot = (u32)sg_slot;
		sg_slot_ptr = (u64 *)((u8 *)vdev->ring_mem + QIV_VIDEO_SG_TABLE_OFFSET +
				      (size_t)sg_slot * QIV_VIDEO_SG_SLOT_SIZE);
		for (i = 0u; i < page_count; ++i)
			WRITE_ONCE(sg_slot_ptr[i], (u64)page_to_phys(pages[i]));
	}

	ret = qiv_video_rpc_locked(vdev, &req, &rsp, true, &got_rsp);

	if (sg_slot >= 0) {
		if (got_rsp || atomic_read(&vdev->removing) || ret == -EAGAIN) {
			qiv_video_slot_complete(&vdev->slot_tracker, sg_slot);
		} else {
			/* Host may still DMA to/from these pages: quarantine slot & keep pages pinned
			 * until the matching req_id completion is reaped or device is removed. */
			vdev->slot_pages[sg_slot].pages = pages;
			vdev->slot_pages[sg_slot].page_count = page_count;
			qiv_video_slot_quarantine(&vdev->slot_tracker, sg_slot, req.req_id);
			quarantined = true;
		}
	}
	mutex_unlock(&vdev->rpc_lock);

	qiv_video_flush_pending_destroys(vdev);

	if (ret == 0) {
		uarg.status = rsp.status;
		uarg.out_flags = rsp.flags;
		uarg.out_bytes = rsp.out_bytes;
		uarg.coded_width = rsp.coded_width;
		uarg.coded_height = rsp.coded_height;
		uarg.crop_left = rsp.crop_left;
		uarg.crop_top = rsp.crop_top;
		uarg.crop_right = rsp.crop_right;
		uarg.crop_bottom = rsp.crop_bottom;
		uarg.out_pts_us = rsp.pts_us;
		uarg.color_aspect = rsp.color_aspect;

		if (rsp.status == QIV_VIDEO_STATUS_OK && rsp.out_bytes > 0u) {
			if (!pages || rsp.out_bytes > uarg.out_capacity_bytes) {
				uarg.status = QIV_VIDEO_STATUS_EIO;
				uarg.out_bytes = 0u;
			} else {
				ret = qiv_video_copy_to_user_pages(
					pages, page_count,
					(void __user *)(uintptr_t)uarg.out_user_ptr,
					rsp.out_bytes);
			}
		}
	}

	if (!quarantined)
		qiv_video_free_pages(pages, page_count);
	if (ret)
		return ret;
	if (copy_to_user(argp, &uarg, sizeof(uarg)))
		return -EFAULT;
	return 0;
}

static long qiv_video_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qiv_video_fh *fh = filp->private_data;
	struct qiv_video_dev *vdev = fh ? fh->vdev : NULL;
	void __user *argp = (void __user *)arg;

	if (!vdev || !vdev->ctrl || atomic_read(&vdev->removing))
		return -ENODEV;

	switch (cmd) {
	case QIV_VIDEO_IOC_GET_CAPS: {
		struct QivVideoCaps caps;

		memset(&caps, 0, sizeof(caps));
		memcpy(&caps, &vdev->ctrl->caps, sizeof(caps));
		/* active_sessions is updated atomically by the host worker thread. */
		caps.active_sessions = READ_ONCE(vdev->ctrl->caps.active_sessions);
		if (copy_to_user(argp, &caps, sizeof(caps)))
			return -EFAULT;
		return 0;
	}
	case QIV_VIDEO_IOC_CREATE_SESSION: {
		struct QivVideoCreateSessionIoctl uarg;
		struct QivVideoReq req;
		struct QivVideoRsp rsp;
		bool got_rsp = false;
		int ret;
		bool added;

		if (copy_from_user(&uarg, argp, sizeof(uarg)))
			return -EFAULT;

		memset(&req, 0, sizeof(req));
		req.opcode = QIV_VIDEO_OP_CREATE_SESSION;
		req.flags = uarg.flags;
		req.codec_id = uarg.codec_id;
		req.caller_uid = (u32)from_kuid(&init_user_ns, current_euid());
		req.caller_tgid = (u32)task_tgid_nr(current);
		req.on_behalf_uid = uarg.on_behalf_uid;
		req.width = uarg.width;
		req.height = uarg.height;
		req.bitrate_bps = uarg.bitrate_bps;
		req.fps = uarg.fps;
		req.intra_period = uarg.intra_period;
		req.color_aspect = uarg.color_aspect;

		mutex_lock(&vdev->rpc_lock);
		ret = qiv_video_rpc_locked(vdev, &req, &rsp, true, &got_rsp);
		if (ret != 0 && !got_rsp && ret != -EAGAIN && !atomic_read(&vdev->removing)) {
			(void)qiv_video_orphan_record(
				&vdev->orphan_creates, req.req_id, req.caller_uid, req.caller_tgid);
		}
		mutex_unlock(&vdev->rpc_lock);

		qiv_video_flush_pending_destroys(vdev);

		if (ret) {
			/* If interrupted after host created a session, tear it down cleanly. */
			if (got_rsp && rsp.status == QIV_VIDEO_STATUS_OK && rsp.session_id != 0u)
				qiv_video_destroy_session_host(
					vdev, rsp.session_id, req.caller_uid, req.caller_tgid);
			return ret;
		}

		uarg.status = rsp.status;
		uarg.session_id = rsp.session_id;
		if (rsp.status == QIV_VIDEO_STATUS_OK && rsp.session_id != 0u) {
			mutex_lock(&fh->lock);
			added = qiv_video_fh_add_session_locked(
				fh, rsp.session_id, req.caller_uid, req.caller_tgid);
			mutex_unlock(&fh->lock);
			if (!added) {
				qiv_video_destroy_session_host(
					vdev, rsp.session_id, req.caller_uid, req.caller_tgid);
				return -ENOSPC;
			}
			if (copy_to_user(argp, &uarg, sizeof(uarg))) {
				mutex_lock(&fh->lock);
				(void)qiv_video_fh_remove_session_locked(fh, rsp.session_id, NULL);
				mutex_unlock(&fh->lock);
				qiv_video_destroy_session_host(
					vdev, rsp.session_id, req.caller_uid, req.caller_tgid);
				return -EFAULT;
			}
			return 0;
		}
		if (copy_to_user(argp, &uarg, sizeof(uarg)))
			return -EFAULT;
		return 0;
	}
	case QIV_VIDEO_IOC_DESTROY_SESSION: {
		u32 session_id = 0u;
		struct qiv_video_fh_session removed_sess;
		bool removed;

		if (copy_from_user(&session_id, argp, sizeof(session_id)))
			return -EFAULT;
		memset(&removed_sess, 0, sizeof(removed_sess));
		mutex_lock(&fh->lock);
		removed = qiv_video_fh_remove_session_locked(fh, session_id, &removed_sess);
		mutex_unlock(&fh->lock);
		if (!removed)
			return -EACCES;
		qiv_video_destroy_session_host(
			vdev, removed_sess.session_id, removed_sess.owner_uid, removed_sess.owner_tgid);
		return 0;
	}
	case QIV_VIDEO_IOC_SUBMIT:
		return qiv_video_handle_submit(fh, 0u, argp);
	case QIV_VIDEO_IOC_FLUSH:
		return qiv_video_handle_submit(fh, QIV_VIDEO_OP_FLUSH, argp);
	case QIV_VIDEO_IOC_DRAIN:
		return qiv_video_handle_submit(fh, QIV_VIDEO_OP_DRAIN, argp);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qiv_video_fops = {
	.owner          = THIS_MODULE,
	.open           = qiv_video_open,
	.release        = qiv_video_release,
	.unlocked_ioctl = qiv_video_ioctl,
	.llseek         = noop_llseek,
};

static int qiv_video_probe(struct qiv_device *qdev)
{
	struct qiv_video_dev *vdev;
	unsigned long flags;
	int ret;

	vdev = kzalloc(sizeof(*vdev), GFP_KERNEL);
	if (!vdev)
		return -ENOMEM;

	kref_init(&vdev->refcount);
	vdev->qdev = qdev;
	mutex_init(&vdev->rpc_lock);
	qiv_video_slot_tracker_init(&vdev->slot_tracker);
	qiv_video_orphan_tracker_init(&vdev->orphan_creates);
	atomic64_set(&vdev->next_req_id, 0);
	init_waitqueue_head(&vdev->rsp_wq);
	atomic_set(&vdev->removing, 0);

	if (qdev->ring_size < QIV_VIDEO_RING_TOTAL_SIZE || qdev->aux_size < QIV_VIDEO_AUX_SIZE) {
		ret = -EINVAL;
		goto err_free;
	}

	vdev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	vdev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!vdev->ring_mem || !vdev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (vdev->ctrl->caps.magic != QIV_VIDEO_MAGIC ||
	    vdev->ctrl->caps.version != QIV_VIDEO_VERSION) {
		ret = -EINVAL;
		goto err_unmap;
	}

	if (qiv_ring_attach(&vdev->req_ring,
			    (u8 *)vdev->ring_mem + QIV_VIDEO_REQ_RING_OFFSET,
			    sizeof(struct QivRingHeader) + QIV_VIDEO_REQ_RING_CAP) != 0 ||
	    qiv_ring_attach(&vdev->rsp_ring,
			    (u8 *)vdev->ring_mem + QIV_VIDEO_RSP_RING_OFFSET,
			    sizeof(struct QivRingHeader) + QIV_VIDEO_RSP_RING_CAP) != 0) {
		pr_err("qiv_video: qiv_ring_attach failed\n");
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = request_irq(qdev->irq, qiv_video_irq, 0, "qiv_video", vdev);
	if (ret) {
		pr_err("qiv_video: request_irq(%d, gsi=%u) failed: %d\n",
		       qdev->irq, qdev->gsi, ret);
		goto err_unmap;
	}

	vdev->misc.minor = MISC_DYNAMIC_MINOR;
	vdev->misc.name = "qiv_video";
	vdev->misc.fops = &qiv_video_fops;
	vdev->misc.mode = 0660;

	spin_lock_irqsave(&g_qiv_video_lock, flags);
	g_qiv_video = vdev;
	spin_unlock_irqrestore(&g_qiv_video_lock, flags);

	ret = misc_register(&vdev->misc);
	if (ret) {
		spin_lock_irqsave(&g_qiv_video_lock, flags);
		g_qiv_video = NULL;
		spin_unlock_irqrestore(&g_qiv_video_lock, flags);
		goto err_irq;
	}

	smp_store_release(&vdev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, vdev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_video: ready (/dev/qiv_video, codecs_mask=0x%x, irq=%d)\n",
		vdev->ctrl->caps.supported_codecs_mask, qdev->irq);
	return 0;

err_irq:
	free_irq(qdev->irq, vdev);
err_unmap:
	if (vdev->ctrl)
		memunmap(vdev->ctrl);
	if (vdev->ring_mem)
		memunmap(vdev->ring_mem);
err_free:
	kfree(vdev);
	return ret;
}

static void qiv_video_remove(struct qiv_device *qdev)
{
	struct qiv_video_dev *vdev = dev_get_drvdata(&qdev->dev);
	unsigned long flags;

	if (!vdev)
		return;
	atomic_set(&vdev->removing, 1);
	spin_lock_irqsave(&g_qiv_video_lock, flags);
	if (g_qiv_video == vdev)
		g_qiv_video = NULL;
	spin_unlock_irqrestore(&g_qiv_video_lock, flags);

	smp_store_release(&vdev->ctrl->guest_ready, 0u);
	wake_up_all(&vdev->rsp_wq);
	qiv_bus_set_device_ready(qdev, false);
	free_irq(qdev->irq, vdev);
	misc_deregister(&vdev->misc);
	/* Release probe reference; actual memunmap/kfree waits until last open fd closes. */
	kref_put(&vdev->refcount, qiv_video_dev_release);
}

static struct qiv_driver qiv_video_driver = {
	.driver = {
		.name = "qiv_video",
	},
	.device_id = QIV_DEV_VIDEO,
	.probe     = qiv_video_probe,
	.remove    = qiv_video_remove,
};

static int __init qiv_video_init(void)
{
	return qiv_register_driver(&qiv_video_driver);
}
device_initcall(qiv_video_init);
