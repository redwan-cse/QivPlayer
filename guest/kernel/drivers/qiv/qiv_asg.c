// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/wait.h>

#include <qiv/abi/qiv_asg_abi.h>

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
};

struct qiv_asg_fh {
	struct qiv_asg_dev *adev;
	struct mutex lock;
	bool has_ctx;
	u32 ctx_id;
	u64 slot_gpa;
	u64 slot_size;
};

static struct qiv_asg_dev *g_qiv_asg_dev;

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
	file->private_data = fh;
	return 0;
}

static int qiv_asg_release(struct inode *inode, struct file *file)
{
	struct qiv_asg_fh *fh = file->private_data;

	if (!fh)
		return 0;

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
		/* Clear any stale IRQ bit from a previously recycled slot ID. */
		(void)qiv_asg_consume_irq_bit(adev, fh->ctx_id);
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
	qiv_bus_set_device_ready(qdev, false);
	misc_deregister(&adev->miscdev);
	g_qiv_asg_dev = NULL;
	free_irq(qdev->irq, adev);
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
