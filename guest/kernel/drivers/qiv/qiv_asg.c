// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cred.h>
#include <linux/dma-fence.h>
#include <linux/errno.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/wait.h>

#include <qiv/abi/qiv_asg_abi.h>

struct qiv_asg_fh;

struct qiv_asg_fence {
	struct dma_fence base;
	struct list_head dev_node;
	struct list_head fh_node;
	struct qiv_asg_fh *owner_fh;
	u64 sync_id;
	u32 epoch;
	bool linked;
};

struct qiv_asg_dev {
	struct qiv_device *qdev;
	struct miscdevice miscdev;
	void *ring_mem;
	struct QivAsgControlPage *ctrl;
	struct qiv_ring_view ctrl_req_ring;
	struct qiv_ring_view ctrl_rsp_ring;
	struct mutex ctrl_lock;
	atomic64_t next_req_id;
	wait_queue_head_t ctrl_wq;
	wait_queue_head_t ctx_wq[QIV_ASG_MAX_CONTEXTS];
	wait_queue_head_t reset_wq;
	atomic_t removing;

	/* Real dma_fence / sync_file tracking (Phase 7B.6A #6) */
	spinlock_t fence_lock;
	u64 fence_ctx;
	atomic64_t fence_seqno;
	struct list_head pending_fences;
	u32 pending_fence_count;
	u32 sync_done_tail;
	u32 last_sync_reset_epoch;
	u64 sync_ring_overruns;
	u64 recent_done[QIV_ASG_SYNC_RING_SIZE];
	u32 recent_done_pos;
	u32 recent_done_count;
};

struct qiv_asg_fh {
	struct qiv_asg_dev *adev;
	struct mutex lock;
	bool has_ctx;
	u32 ctx_id;
	u64 slot_gpa;
	u64 slot_size;
	struct list_head pending_fences;
	u32 pending_fence_count;
};

static struct qiv_asg_dev *g_qiv_asg_dev;

static const char *qiv_asg_fence_driver_name(struct dma_fence *fence)
{
	return "qiv_asg";
}

static const char *qiv_asg_fence_timeline_name(struct dma_fence *fence)
{
	return "qiv_sync";
}

static const struct dma_fence_ops qiv_asg_fence_ops = {
	.get_driver_name = qiv_asg_fence_driver_name,
	.get_timeline_name = qiv_asg_fence_timeline_name,
};

static void qiv_asg_unlink_fence_locked(struct qiv_asg_dev *adev,
					struct qiv_asg_fence *qf,
					int err,
					struct list_head *to_put)
{
	if (!qf->linked)
		return;
	list_del_init(&qf->dev_node);
	list_del_init(&qf->fh_node);
	if (adev->pending_fence_count > 0u)
		adev->pending_fence_count--;
	if (qf->owner_fh && qf->owner_fh->pending_fence_count > 0u)
		qf->owner_fh->pending_fence_count--;
	qf->owner_fh = NULL;
	qf->linked = false;
	if (err != 0)
		dma_fence_set_error(&qf->base, err);
	dma_fence_signal_locked(&qf->base);
	list_add_tail(&qf->dev_node, to_put);
}

static void qiv_asg_put_fence_list(struct list_head *to_put)
{
	struct qiv_asg_fence *qf, *tmp;

	list_for_each_entry_safe(qf, tmp, to_put, dev_node) {
		list_del_init(&qf->dev_node);
		dma_fence_put(&qf->base);
	}
}

static bool qiv_asg_recent_done_contains_locked(const struct qiv_asg_dev *adev, u64 sync_id)
{
	u32 i;

	for (i = 0; i < adev->recent_done_count; ++i) {
		if (adev->recent_done[i] == sync_id)
			return true;
	}
	return false;
}

static void qiv_asg_scrub_recent_done_ctx_locked(struct qiv_asg_dev *adev, u32 ctx_id)
{
	u32 i;
	const u64 target_hi = (u64)(ctx_id + 1u);

	for (i = 0; i < adev->recent_done_count; ++i) {
		if ((adev->recent_done[i] >> 48) == target_hi)
			adev->recent_done[i] = 0ULL;
	}
}

static void qiv_asg_drain_sync_completions(struct qiv_asg_dev *adev)
{
	LIST_HEAD(to_put);
	unsigned long flags;
	bool epoch_changed = false;
	u32 epoch;
	u32 head;
	u32 pending;

	spin_lock_irqsave(&adev->fence_lock, flags);

	epoch = smp_load_acquire(&adev->ctrl->sync_reset_epoch);
	if (epoch != adev->last_sync_reset_epoch) {
		struct qiv_asg_fence *qf, *tmp;

		adev->last_sync_reset_epoch = epoch;
		adev->sync_done_tail = smp_load_acquire(&adev->ctrl->sync_done_head);
		adev->recent_done_count = 0u;
		adev->recent_done_pos = 0u;
		epoch_changed = true;

		list_for_each_entry_safe(qf, tmp, &adev->pending_fences, dev_node) {
			if (qf->epoch != epoch)
				qiv_asg_unlink_fence_locked(adev, qf, -EPIPE, &to_put);
		}
	}

	head = smp_load_acquire(&adev->ctrl->sync_done_head);
	pending = head - adev->sync_done_tail;
	if (pending > QIV_ASG_SYNC_RING_SIZE) {
		/*
		 * Only vkQueueSignalReleaseImageANDROID presents append to
		 * sync_done_ids[], so >64 unconsumed completions indicates a
		 * severe IRQ delay or stalled guest. Do not bulk-signal
		 * unrelated pending fences (they may still be active on the
		 * host GPU); advance to the newest window and emit rate-limited
		 * diagnostics.
		 */
		adev->sync_ring_overruns += (u64)(pending - QIV_ASG_SYNC_RING_SIZE);
		pr_warn_ratelimited("qiv_asg: sync_done_ids overrun (%u dropped, total=%llu)\n",
				    pending - QIV_ASG_SYNC_RING_SIZE,
				    (unsigned long long)adev->sync_ring_overruns);
		adev->sync_done_tail = head - QIV_ASG_SYNC_RING_SIZE;
	}

	while (adev->sync_done_tail != head) {
		u64 done_id = READ_ONCE(
			adev->ctrl->sync_done_ids[adev->sync_done_tail & (QIV_ASG_SYNC_RING_SIZE - 1u)]);
		adev->sync_done_tail++;
		if (done_id == 0ULL)
			continue;

		adev->recent_done[adev->recent_done_pos & (QIV_ASG_SYNC_RING_SIZE - 1u)] = done_id;
		adev->recent_done_pos++;
		if (adev->recent_done_count < QIV_ASG_SYNC_RING_SIZE)
			adev->recent_done_count++;

		{
			struct qiv_asg_fence *qf, *tmp;

			list_for_each_entry_safe(qf, tmp, &adev->pending_fences, dev_node) {
				if (qf->sync_id == done_id)
					qiv_asg_unlink_fence_locked(adev, qf, 0, &to_put);
			}
		}
	}

	spin_unlock_irqrestore(&adev->fence_lock, flags);
	qiv_asg_put_fence_list(&to_put);
	if (epoch_changed)
		wake_up_interruptible_all(&adev->reset_wq);
}

static void qiv_asg_set_notify_bit(struct qiv_asg_dev *adev, u32 ctx_id)
{
	u32 word = ctx_id / 64u;
	u64 bit = 1ULL << (ctx_id % 64u);
	atomic64_t *slot = (atomic64_t *)&adev->ctrl->notify_bitmap[word];

	atomic64_or((s64)bit, slot);
	smp_mb();
	qiv_bus_ring_doorbell(adev->qdev);
}

static bool qiv_asg_consume_irq_bit(struct qiv_asg_dev *adev, u32 ctx_id)
{
	u32 word = ctx_id / 64u;
	u64 bit = 1ULL << (ctx_id % 64u);
	atomic64_t *slot = (atomic64_t *)&adev->ctrl->irq_bitmap[word];
	s64 old = atomic64_fetch_and(~(s64)bit, slot);

	return ((u64)old & bit) != 0ULL;
}

static irqreturn_t qiv_asg_irq(int irq, void *dev_id)
{
	struct qiv_asg_dev *adev = dev_id;
	u32 w;

	if (xchg(&adev->ctrl->ctrl_irq_pending, 0u) != 0u)
		wake_up_all(&adev->ctrl_wq);

	for (w = 0; w < 2u; ++w) {
		u64 bits = smp_load_acquire(&adev->ctrl->irq_bitmap[w]);

		while (bits != 0ULL) {
			unsigned long bit = __ffs64(bits);
			u32 ctx_id = w * 64u + (u32)bit;

			bits &= (bits - 1ULL);
			if (ctx_id < QIV_ASG_MAX_CONTEXTS)
				wake_up_interruptible_all(&adev->ctx_wq[ctx_id]);
		}
	}

	qiv_asg_drain_sync_completions(adev);
	return IRQ_HANDLED;
}

static int qiv_asg_drain_rsp_uninterruptible(struct qiv_asg_dev *adev,
					     u64 target_req_id,
					     struct QivAsgCtrlRsp *rsp,
					     unsigned int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);

	for (;;) {
		unsigned long rem = time_after(deadline, jiffies) ? (deadline - jiffies) : 0;
		long wait_rc;

		if (rem == 0)
			return -ETIMEDOUT;

		wait_rc = wait_event_timeout(
			adev->ctrl_wq,
			qiv_ring_readable(&adev->ctrl_rsp_ring) >= sizeof(*rsp),
			rem);
		if (wait_rc == 0)
			return -ETIMEDOUT;

		if (qiv_ring_pop(&adev->ctrl_rsp_ring, rsp, sizeof(*rsp)) != sizeof(*rsp))
			return -EIO;
		if (rsp->req_id == target_req_id)
			return 0;
	}
}

static int qiv_asg_ctrl_rpc_locked(struct qiv_asg_dev *adev,
				   struct QivAsgCtrlReq *req,
				   struct QivAsgCtrlRsp *rsp,
				   bool interruptible)
{
	bool should_ring = false;
	long wait_rc;

	memset(rsp, 0, sizeof(*rsp));
	req->req_id = (u64)atomic64_inc_return(&adev->next_req_id);
	if (!qiv_ring_push(&adev->ctrl_req_ring, req, sizeof(*req), &should_ring))
		return -EAGAIN;

	/* Always ring doorbell on control RPCs so host processes create/destroy promptly. */
	qiv_bus_ring_doorbell(adev->qdev);

	if (!interruptible)
		return qiv_asg_drain_rsp_uninterruptible(adev, req->req_id, rsp, 5000);

	for (;;) {
		wait_rc = wait_event_interruptible_timeout(
			adev->ctrl_wq,
			qiv_ring_readable(&adev->ctrl_rsp_ring) >= sizeof(*rsp),
			msecs_to_jiffies(5000));
		if (wait_rc < 0) {
			/* Reap the already-queued RPC response so ring stays synchronized. */
			(void)qiv_asg_drain_rsp_uninterruptible(adev, req->req_id, rsp, 2000);
			return (int)wait_rc;
		}
		if (wait_rc == 0)
			return -ETIMEDOUT;
		if (qiv_ring_pop(&adev->ctrl_rsp_ring, rsp, sizeof(*rsp)) != sizeof(*rsp))
			return -EIO;
		if (rsp->req_id == req->req_id)
			return 0;
	}
}

static int qiv_asg_ctrl_rpc(struct qiv_asg_dev *adev,
			    struct QivAsgCtrlReq *req,
			    struct QivAsgCtrlRsp *rsp,
			    bool interruptible)
{
	int ret;

	mutex_lock(&adev->ctrl_lock);
	ret = qiv_asg_ctrl_rpc_locked(adev, req, rsp, interruptible);
	mutex_unlock(&adev->ctrl_lock);
	return ret;
}

static int qiv_asg_open(struct inode *inode, struct file *file)
{
	struct qiv_asg_dev *adev = g_qiv_asg_dev;
	struct qiv_asg_fh *fh;

	if (!adev)
		return -ENODEV;

	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh)
		return -ENOMEM;

	fh->adev = adev;
	mutex_init(&fh->lock);
	INIT_LIST_HEAD(&fh->pending_fences);
	fh->pending_fence_count = 0u;
	file->private_data = fh;
	return 0;
}

static int qiv_asg_release(struct inode *inode, struct file *file)
{
	struct qiv_asg_fh *fh = file->private_data;
	LIST_HEAD(to_put);
	unsigned long flags;

	if (!fh)
		return 0;

	/* Error-signal and unlink all pending dma_fences owned by this file on close/SIGKILL,
	 * and scrub recent_done[] entries belonging to this ctx_id so slot reuse cannot collide. */
	spin_lock_irqsave(&fh->adev->fence_lock, flags);
	{
		struct qiv_asg_fence *qf, *tmp;

		list_for_each_entry_safe(qf, tmp, &fh->pending_fences, fh_node)
			qiv_asg_unlink_fence_locked(fh->adev, qf, -EPIPE, &to_put);
		if (fh->has_ctx)
			qiv_asg_scrub_recent_done_ctx_locked(fh->adev, fh->ctx_id);
	}
	spin_unlock_irqrestore(&fh->adev->fence_lock, flags);
	qiv_asg_put_fence_list(&to_put);

	/*
	 * Linux invokes release() only after every fd AND every mmap VMA referencing
	 * this struct file has been unmapped, so the host can safely unmap/decommit
	 * the 4 MiB slot immediately on DESTROY_CTX.
	 */
	if (fh->has_ctx) {
		struct QivAsgCtrlReq req;
		struct QivAsgCtrlRsp rsp;

		memset(&req, 0, sizeof(req));
		req.opcode = QIV_ASG_CTRL_DESTROY_CTX;
		req.ctx_id = fh->ctx_id;
		/* Uninterruptible wait so SIGKILL release() still awaits host slot decommit. */
		(void)qiv_asg_ctrl_rpc(fh->adev, &req, &rsp, false);
		fh->has_ctx = false;
	}

	kfree(fh);
	return 0;
}

static bool qiv_asg_create_rsp_ok(const struct QivAsgCtrlRsp *rsp)
{
	return rsp->status == 0u && rsp->ctx_id < QIV_ASG_MAX_CONTEXTS &&
	       rsp->slot_size == QIV_ASG_SLOT_SIZE &&
	       rsp->slot_gpa >= QIV_GPA_ASG_BASE &&
	       rsp->slot_gpa - QIV_GPA_ASG_BASE <= QIV_GPA_ASG_SIZE - rsp->slot_size;
}

static long qiv_asg_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct qiv_asg_fh *fh = file->private_data;
	struct qiv_asg_dev *adev = fh->adev;

	switch (cmd) {
	case QIV_ASG_IOCTL_CREATE_CTX: {
		struct QivAsgCreateCtxIoctl uarg;
		struct QivAsgCtrlReq req;
		struct QivAsgCtrlRsp rsp;
		int ret;

		if (copy_from_user(&uarg, (void __user *)arg, sizeof(uarg)))
			return -EFAULT;

		mutex_lock(&fh->lock);
		if (fh->has_ctx) {
			mutex_unlock(&fh->lock);
			return -EBUSY;
		}

		memset(&req, 0, sizeof(req));
		req.opcode = QIV_ASG_CTRL_CREATE_CTX;
		req.flags = uarg.flags;
		/* Kernel-authenticated guest caller identity (tgid in arg0, effective uid in arg1). */
		req.arg0 = (u64)task_tgid_nr(current);
		req.arg1 = (u64)from_kuid(&init_user_ns, current_euid());

		mutex_lock(&adev->ctrl_lock);
		ret = qiv_asg_ctrl_rpc_locked(adev, &req, &rsp, true);
		if ((ret != 0 || !qiv_asg_create_rsp_ok(&rsp)) && ret != -EAGAIN) {
			/* The request reached the ring, so the host may have made a context for it. */
			struct QivAsgCtrlReq areq;
			struct QivAsgCtrlRsp arsp;

			memset(&areq, 0, sizeof(areq));
			areq.opcode = QIV_ASG_CTRL_ABORT_CREATE;
			areq.arg0 = req.req_id;
			(void)qiv_asg_ctrl_rpc_locked(adev, &areq, &arsp, false);
		}
		mutex_unlock(&adev->ctrl_lock);
		if (ret) {
			mutex_unlock(&fh->lock);
			return ret;
		}
		if (!qiv_asg_create_rsp_ok(&rsp)) {
			mutex_unlock(&fh->lock);
			return rsp.status ? -(int)rsp.status : -EIO;
		}

		fh->ctx_id = rsp.ctx_id;
		fh->slot_gpa = rsp.slot_gpa;
		fh->slot_size = rsp.slot_size;
		fh->has_ctx = true;
		/* Clear any stale IRQ bit and recent_done entries from a previously recycled slot ID. */
		(void)qiv_asg_consume_irq_bit(adev, fh->ctx_id);
		{
			unsigned long fflags;

			spin_lock_irqsave(&adev->fence_lock, fflags);
			qiv_asg_scrub_recent_done_ctx_locked(adev, fh->ctx_id);
			spin_unlock_irqrestore(&adev->fence_lock, fflags);
		}
		mutex_unlock(&fh->lock);

		uarg.ctx_id = fh->ctx_id;
		uarg.slot_size = fh->slot_size;
		uarg.to_host_offset = QIV_ASG_TO_HOST_OFFSET;
		uarg.from_host_offset = QIV_ASG_FROM_HOST_OFFSET;
		if (copy_to_user((void __user *)arg, &uarg, sizeof(uarg)))
			return -EFAULT;
		return 0;
	}
	case QIV_ASG_IOCTL_NOTIFY: {
		u32 ctx_id;

		mutex_lock(&fh->lock);
		if (!fh->has_ctx) {
			mutex_unlock(&fh->lock);
			return -EINVAL;
		}
		ctx_id = fh->ctx_id;
		mutex_unlock(&fh->lock);

		qiv_asg_set_notify_bit(adev, ctx_id);
		return 0;
	}
	case QIV_ASG_IOCTL_WAIT: {
		u32 timeout_ms = 0;
		u32 ctx_id;
		long rc;

		if (copy_from_user(&timeout_ms, (void __user *)arg, sizeof(timeout_ms)))
			return -EFAULT;
		if (timeout_ms == 0u)
			timeout_ms = 1u;
		if (timeout_ms > 5000u)
			timeout_ms = 5000u;

		mutex_lock(&fh->lock);
		if (!fh->has_ctx) {
			mutex_unlock(&fh->lock);
			return -EINVAL;
		}
		ctx_id = fh->ctx_id;
		mutex_unlock(&fh->lock);

		rc = wait_event_interruptible_timeout(
			adev->ctx_wq[ctx_id],
			qiv_asg_consume_irq_bit(adev, ctx_id),
			msecs_to_jiffies(timeout_ms));
		if (rc < 0)
			return rc;
		if (rc == 0)
			return -ETIMEDOUT;
		return 0;
	}
	case QIV_ASG_IOCTL_GET_VBLANK: {
		struct QivAsgVblankTelemetry snap;
		const struct QivAsgVblankTelemetry *src = &adev->ctrl->vblank;
		u32 retry;

		memset(&snap, 0, sizeof(snap));
		for (retry = 0; retry < 16u; ++retry) {
			u32 seq1 = smp_load_acquire(&src->seq);
			u32 seq2;

			if (seq1 & 1u) {
				cpu_relax();
				continue;
			}
			snap.seq = seq1;
			snap.flags = READ_ONCE(src->flags);
			snap.host_vblank_ns = READ_ONCE(src->host_vblank_ns);
			snap.host_period_ns = READ_ONCE(src->host_period_ns);
			snap.host_vblank_count = READ_ONCE(src->host_vblank_count);
			snap.target_refresh_hz = READ_ONCE(src->target_refresh_hz);
			snap.reserved0 = 0u;
			snap.host_qpc_now_ns = READ_ONCE(src->host_qpc_now_ns);
			snap.reserved1[0] = 0ULL;
			snap.reserved1[1] = 0ULL;
			smp_rmb();
			seq2 = READ_ONCE(src->seq);
			if (seq1 == seq2) {
				if (copy_to_user((void __user *)arg, &snap, sizeof(snap)))
					return -EFAULT;
				return 0;
			}
			cpu_relax();
		}
		return -EAGAIN;
	}
	case QIV_ASG_IOCTL_CREATE_SYNC_FENCE: {
		struct QivAsgSyncFenceIoctl uarg;
		struct qiv_asg_fence *qf;
		struct sync_file *sf;
		int fd;
		bool signaled_mode;

		if (copy_from_user(&uarg, (void __user *)arg, sizeof(uarg)))
			return -EFAULT;
		if ((uarg.flags & ~QIV_ASG_SYNC_FLAG_SIGNALED) != 0u)
			return -EINVAL;

		signaled_mode = (uarg.flags & QIV_ASG_SYNC_FLAG_SIGNALED) != 0u;
		if (!signaled_mode) {
			bool has_ctx;
			u32 ctx_id = 0u;

			if (uarg.sync_id == 0ULL)
				return -EINVAL;
			mutex_lock(&fh->lock);
			has_ctx = fh->has_ctx;
			ctx_id = fh->ctx_id;
			mutex_unlock(&fh->lock);
			if (!has_ctx)
				return -EINVAL;
			if (!qiv_asg_sync_id_owned_by_ctx(uarg.sync_id, ctx_id))
				return -EPERM;
		}

		qf = kzalloc(sizeof(*qf), GFP_KERNEL);
		if (!qf)
			return -ENOMEM;

		INIT_LIST_HEAD(&qf->dev_node);
		INIT_LIST_HEAD(&qf->fh_node);
		dma_fence_init(&qf->base,
			       &qiv_asg_fence_ops,
			       &adev->fence_lock,
			       adev->fence_ctx,
			       (u64)atomic64_inc_return(&adev->fence_seqno));

		if (signaled_mode) {
			dma_fence_signal(&qf->base);
			sf = sync_file_create(&qf->base);
			dma_fence_put(&qf->base);
			if (!sf)
				return -ENOMEM;
			fd = get_unused_fd_flags(O_CLOEXEC);
			if (fd < 0) {
				fput(sf->file);
				return fd;
			}
			uarg.out_fd = fd;
			if (copy_to_user((void __user *)arg, &uarg, sizeof(uarg))) {
				put_unused_fd(fd);
				fput(sf->file);
				return -EFAULT;
			}
			fd_install(fd, sf->file);
			return 0;
		}

		/* Live async fence: create sync_file & fd before taking spinlock. */
		sf = sync_file_create(&qf->base);
		if (!sf) {
			dma_fence_put(&qf->base);
			return -ENOMEM;
		}
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			fput(sf->file);
			dma_fence_put(&qf->base);
			return fd;
		}

		{
			unsigned long flags;
			bool already_done = false;
			bool quota_ok = false;

			spin_lock_irqsave(&adev->fence_lock, flags);
			if (qiv_asg_recent_done_contains_locked(adev, uarg.sync_id)) {
				dma_fence_signal_locked(&qf->base);
				already_done = true;
			} else {
				quota_ok = qiv_asg_sync_quota_allows(
					fh->pending_fence_count, adev->pending_fence_count) != 0;
				if (quota_ok) {
					qf->owner_fh = fh;
					qf->sync_id = uarg.sync_id;
					qf->epoch = smp_load_acquire(&adev->ctrl->sync_reset_epoch);
					qf->linked = true;
					list_add_tail(&qf->dev_node, &adev->pending_fences);
					list_add_tail(&qf->fh_node, &fh->pending_fences);
					fh->pending_fence_count++;
					adev->pending_fence_count++;
				}
			}
			spin_unlock_irqrestore(&adev->fence_lock, flags);

			if (already_done) {
				dma_fence_put(&qf->base);
			} else if (!quota_ok) {
				put_unused_fd(fd);
				fput(sf->file);
				dma_fence_put(&qf->base);
				return -ENOSPC;
			}
		}

		uarg.out_fd = fd;
		if (copy_to_user((void __user *)arg, &uarg, sizeof(uarg))) {
			LIST_HEAD(to_put);
			unsigned long flags;

			spin_lock_irqsave(&adev->fence_lock, flags);
			if (qf->linked)
				qiv_asg_unlink_fence_locked(adev, qf, -EFAULT, &to_put);
			spin_unlock_irqrestore(&adev->fence_lock, flags);
			qiv_asg_put_fence_list(&to_put);

			put_unused_fd(fd);
			fput(sf->file);
			return -EFAULT;
		}
		fd_install(fd, sf->file);
		return 0;
	}
	case QIV_ASG_IOCTL_QUERY_MEMTRACK: {
		struct QivAsgMemtrackIoctl uarg;
		struct QivAsgCtrlReq req;
		struct QivAsgCtrlRsp rsp;
		u32 caller_euid = from_kuid_munged(&init_user_ns, current_euid());
		u32 query_uid;
		int ret;

		if (!qiv_asg_memtrack_caller_allowed(caller_euid))
			return -EACCES;
		if (copy_from_user(&uarg, (void __user *)arg, sizeof(uarg)))
			return -EFAULT;
		if (uarg.target_pid < 0)
			return -EINVAL;

		query_uid = uarg.target_uid;
		if (uarg.target_pid > 0) {
			struct task_struct *task;
			bool found = false;

			rcu_read_lock();
			task = pid_task(find_vpid(uarg.target_pid), PIDTYPE_PID);
			if (task) {
				const struct cred *tcred = __task_cred(task);

				query_uid = from_kuid_munged(&init_user_ns, tcred->euid);
				found = true;
			}
			rcu_read_unlock();

			if (!found) {
				uarg.gl_bytes = 0ULL;
				uarg.gfx_bytes = 0ULL;
				if (copy_to_user((void __user *)arg, &uarg, sizeof(uarg)))
					return -EFAULT;
				return 0;
			}
		}

		memset(&req, 0, sizeof(req));
		req.opcode = QIV_ASG_CTRL_QUERY_MEMTRACK;
		req.arg0 = (u64)query_uid;
		ret = qiv_asg_ctrl_rpc(adev, &req, &rsp, true);
		if (ret)
			return ret;
		if (rsp.status != 0u)
			return -(int)rsp.status;

		uarg.target_uid = query_uid;
		uarg.gl_bytes = rsp.arg0;
		uarg.gfx_bytes = rsp.arg1;
		if (copy_to_user((void __user *)arg, &uarg, sizeof(uarg)))
			return -EFAULT;
		return 0;
	}
	case QIV_ASG_IOCTL_WAIT_RESET: {
		u32 observed_epoch = 0u;
		u32 cur_epoch;
		int wrc;

		if (copy_from_user(&observed_epoch, (void __user *)arg, sizeof(observed_epoch)))
			return -EFAULT;

		if (observed_epoch == QIV_ASG_RESET_EPOCH_QUERY) {
			cur_epoch = smp_load_acquire(&adev->ctrl->sync_reset_epoch);
			if (copy_to_user((void __user *)arg, &cur_epoch, sizeof(cur_epoch)))
				return -EFAULT;
			return 0;
		}

		wrc = wait_event_interruptible(
			adev->reset_wq,
			atomic_read(&adev->removing) != 0 ||
				smp_load_acquire(&adev->ctrl->sync_reset_epoch) != observed_epoch);
		if (wrc < 0)
			return wrc;
		if (atomic_read(&adev->removing) != 0)
			return -ENODEV;

		cur_epoch = smp_load_acquire(&adev->ctrl->sync_reset_epoch);
		if (copy_to_user((void __user *)arg, &cur_epoch, sizeof(cur_epoch)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static int qiv_asg_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct qiv_asg_fh *fh = file->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;
	u64 slot_gpa;
	u64 slot_size;
	int ret;

	if (vma->vm_pgoff != 0 || !(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	mutex_lock(&fh->lock);
	if (!fh->has_ctx) {
		mutex_unlock(&fh->lock);
		return -EINVAL;
	}
	slot_gpa = fh->slot_gpa;
	slot_size = fh->slot_size;
	mutex_unlock(&fh->lock);

	if (size != slot_size)
		return -EINVAL;

	/* Coherent Write-Back mapping for WHPX guest-host shared memory rings. */
	vma->vm_flags |= VM_IO | VM_DONTEXPAND | VM_DONTDUMP;
	ret = remap_pfn_range(vma,
			      vma->vm_start,
			      slot_gpa >> PAGE_SHIFT,
			      size,
			      vma->vm_page_prot);
	return ret;
}

static const struct file_operations qiv_asg_fops = {
	.owner          = THIS_MODULE,
	.open           = qiv_asg_open,
	.release        = qiv_asg_release,
	.unlocked_ioctl = qiv_asg_ioctl,
	.mmap           = qiv_asg_mmap,
	.llseek         = noop_llseek,
};

static int qiv_asg_probe(struct qiv_device *qdev)
{
	struct qiv_asg_dev *adev;
	u32 i;
	int ret;

	adev = kzalloc(sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	adev->qdev = qdev;
	mutex_init(&adev->ctrl_lock);
	atomic64_set(&adev->next_req_id, 0);
	init_waitqueue_head(&adev->ctrl_wq);
	for (i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i)
		init_waitqueue_head(&adev->ctx_wq[i]);
	init_waitqueue_head(&adev->reset_wq);
	atomic_set(&adev->removing, 0);
	spin_lock_init(&adev->fence_lock);
	adev->fence_ctx = dma_fence_context_alloc(1);
	atomic64_set(&adev->fence_seqno, 0);
	INIT_LIST_HEAD(&adev->pending_fences);
	adev->pending_fence_count = 0u;
	adev->recent_done_pos = 0u;
	adev->recent_done_count = 0u;

	adev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	adev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!adev->ring_mem || !adev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (adev->ctrl->magic != QIV_ASG_MAGIC ||
	    adev->ctrl->version != QIV_ASG_VERSION ||
	    adev->ctrl->max_contexts != QIV_ASG_MAX_CONTEXTS ||
	    adev->ctrl->slot_size != QIV_ASG_SLOT_SIZE) {
		pr_err("qiv_asg: guest/host ABI mismatch (magic=0x%08x version=%u expected=%u)\n",
		       adev->ctrl->magic, adev->ctrl->version, QIV_ASG_VERSION);
		ret = -EINVAL;
		goto err_unmap;
	}

	if ((u64)adev->ctrl->ctrl_req_offset > qdev->ring_size ||
	    (u64)adev->ctrl->ctrl_req_size > qdev->ring_size - adev->ctrl->ctrl_req_offset ||
	    (u64)adev->ctrl->ctrl_rsp_offset > qdev->ring_size ||
	    (u64)adev->ctrl->ctrl_rsp_size > qdev->ring_size - adev->ctrl->ctrl_rsp_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&adev->ctrl_req_ring,
			      (u8 *)adev->ring_mem + adev->ctrl->ctrl_req_offset,
			      adev->ctrl->ctrl_req_size);
	if (ret)
		goto err_unmap;

	ret = qiv_ring_attach(&adev->ctrl_rsp_ring,
			      (u8 *)adev->ring_mem + adev->ctrl->ctrl_rsp_offset,
			      adev->ctrl->ctrl_rsp_size);
	if (ret)
		goto err_unmap;

	adev->sync_done_tail = smp_load_acquire(&adev->ctrl->sync_done_head);
	adev->last_sync_reset_epoch = smp_load_acquire(&adev->ctrl->sync_reset_epoch);

	ret = request_irq(qdev->irq, qiv_asg_irq, 0, "qiv_asg", adev);
	if (ret) {
		pr_err("qiv_asg: request_irq(%d, gsi=%u) failed: %d\n",
		       qdev->irq, qdev->gsi, ret);
		goto err_unmap;
	}

	adev->miscdev.minor = MISC_DYNAMIC_MINOR;
	adev->miscdev.name = "qiv_asg";
	adev->miscdev.fops = &qiv_asg_fops;
	adev->miscdev.mode = 0666;

	g_qiv_asg_dev = adev;
	ret = misc_register(&adev->miscdev);
	if (ret) {
		g_qiv_asg_dev = NULL;
		goto err_irq;
	}

	smp_store_release(&adev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, adev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_asg: registered /dev/qiv_asg (aperture=0x%llx, %u x 4 MiB slots, irq=%d)\n",
		(unsigned long long)adev->ctrl->aperture_gpa,
		adev->ctrl->max_contexts,
		qdev->irq);
	return 0;

err_irq:
	free_irq(qdev->irq, adev);
err_unmap:
	if (adev->ctrl)
		memunmap(adev->ctrl);
	if (adev->ring_mem)
		memunmap(adev->ring_mem);
	kfree(adev);
	return ret;
}

static void qiv_asg_remove(struct qiv_device *qdev)
{
	struct qiv_asg_dev *adev = dev_get_drvdata(&qdev->dev);

	if (!adev)
		return;
	smp_store_release(&adev->ctrl->guest_ready, 0u);
	atomic_set(&adev->removing, 1);
	wake_up_all(&adev->reset_wq);
	qiv_bus_set_device_ready(qdev, false);
	misc_deregister(&adev->miscdev);
	g_qiv_asg_dev = NULL;
	free_irq(qdev->irq, adev);
	{
		LIST_HEAD(to_put);
		unsigned long flags;
		struct qiv_asg_fence *qf, *tmp;

		spin_lock_irqsave(&adev->fence_lock, flags);
		list_for_each_entry_safe(qf, tmp, &adev->pending_fences, dev_node)
			qiv_asg_unlink_fence_locked(adev, qf, -ENODEV, &to_put);
		spin_unlock_irqrestore(&adev->fence_lock, flags);
		qiv_asg_put_fence_list(&to_put);
	}
	memunmap(adev->ctrl);
	memunmap(adev->ring_mem);
	kfree(adev);
}

static struct qiv_driver qiv_asg_driver = {
	.driver = {
		.name = "qiv_asg",
	},
	.device_id = QIV_DEV_ASG,
	.probe     = qiv_asg_probe,
	.remove    = qiv_asg_remove,
};

static int __init qiv_asg_init(void)
{
	return qiv_register_driver(&qiv_asg_driver);
}
device_initcall(qiv_asg_init);
