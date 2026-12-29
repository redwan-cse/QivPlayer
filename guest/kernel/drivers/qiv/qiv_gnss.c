// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <qiv/abi/qiv_gnss_abi.h>

#define QIV_GNSS_MIN_WAIT_MS 50u
#define QIV_GNSS_MAX_WAIT_MS 30000u

struct qiv_gnss_dev {
	struct qiv_device *qdev;
	void *ring_mem;
	struct QivGnssControlPage *ctrl;
	struct miscdevice misc;
	struct mutex lock;
	wait_queue_head_t wq;
	atomic_t open_count;
	atomic_t removing;
	int active_streams;
};

struct qiv_gnss_fh {
	struct qiv_gnss_dev *gdev;
	bool started;
};

static struct qiv_gnss_dev *g_qiv_gnss;

static bool qiv_gnss_has_newer_fix(const struct qiv_gnss_dev *gdev, u32 last_seq)
{
	u32 seq;

	if (!gdev || !gdev->ctrl)
		return false;
	seq = smp_load_acquire(&gdev->ctrl->fix_seq);
	return seq != 0u && (seq & 1u) == 0u && seq != last_seq;
}

static int qiv_gnss_read_fix_seqlock(const struct qiv_gnss_dev *gdev, struct QivGnssFix *out)
{
	int tries;

	memset(out, 0, sizeof(*out));
	for (tries = 0; tries < 8; ++tries) {
		u32 seq1 = smp_load_acquire(&gdev->ctrl->fix_seq);
		u32 seq2;

		if (seq1 == 0u || (seq1 & 1u) != 0u) {
			cpu_relax();
			continue;
		}
		/* Raw memcpy avoids touching floating-point fields inside kernel mode. */
		memcpy(out, &gdev->ctrl->latest_fix, sizeof(*out));
		smp_rmb();
		seq2 = READ_ONCE(gdev->ctrl->fix_seq);
		if (seq1 == seq2 && (seq1 & 1u) == 0u) {
			out->fix_seq = seq1;
			return 0;
		}
		cpu_relax();
	}
	return -EAGAIN;
}

static irqreturn_t qiv_gnss_irq(int irq, void *dev_id)
{
	struct qiv_gnss_dev *gdev = dev_id;

	if (gdev)
		wake_up_interruptible(&gdev->wq);
	return IRQ_HANDLED;
}

static int qiv_gnss_open(struct inode *inode, struct file *filp)
{
	struct qiv_gnss_dev *gdev = g_qiv_gnss;
	struct qiv_gnss_fh *fh;

	if (!gdev || atomic_read(&gdev->removing))
		return -ENODEV;
	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh)
		return -ENOMEM;
	fh->gdev = gdev;
	fh->started = false;
	filp->private_data = fh;
	atomic_inc(&gdev->open_count);
	return 0;
}

static int qiv_gnss_release(struct inode *inode, struct file *filp)
{
	struct qiv_gnss_fh *fh = filp->private_data;
	struct qiv_gnss_dev *gdev;

	if (!fh)
		return 0;
	gdev = fh->gdev;
	if (gdev && gdev->ctrl) {
		mutex_lock(&gdev->lock);
		if (fh->started) {
			fh->started = false;
			if (gdev->active_streams > 0)
				--gdev->active_streams;
			if (gdev->active_streams == 0) {
				/* Guarantee immediate host zero-idle return even on HAL crash / SIGKILL. */
				smp_store_release(&gdev->ctrl->stream_state, QIV_GNSS_STATE_STOPPED);
				qiv_bus_ring_doorbell(gdev->qdev);
				wake_up_interruptible(&gdev->wq);
			}
		}
		mutex_unlock(&gdev->lock);
	}
	if (gdev)
		atomic_dec(&gdev->open_count);
	filp->private_data = NULL;
	kfree(fh);
	return 0;
}

static __poll_t qiv_gnss_poll(struct file *filp, poll_table *wait)
{
	struct qiv_gnss_fh *fh = filp->private_data;
	struct qiv_gnss_dev *gdev = fh ? fh->gdev : NULL;

	if (!gdev || !gdev->ctrl || atomic_read(&gdev->removing))
		return EPOLLHUP | EPOLLERR;

	poll_wait(filp, &gdev->wq, wait);
	if (qiv_gnss_has_newer_fix(gdev, 0u))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static long qiv_gnss_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qiv_gnss_fh *fh = filp->private_data;
	struct qiv_gnss_dev *gdev = fh ? fh->gdev : NULL;

	if (!gdev || !gdev->ctrl || atomic_read(&gdev->removing))
		return -ENODEV;

	switch (cmd) {
	case QIV_GNSS_IOC_START: {
		struct QivGnssStartParams params;
		u32 interval_ms;

		if (copy_from_user(&params, (const void __user *)arg, sizeof(params)))
			return -EFAULT;

		interval_ms = params.min_interval_ms;
		if (interval_ms == 0u)
			interval_ms = QIV_GNSS_DEFAULT_INTERVAL_MS;
		interval_ms = clamp_t(u32, interval_ms, QIV_GNSS_MIN_INTERVAL_MS, QIV_GNSS_MAX_INTERVAL_MS);

		mutex_lock(&gdev->lock);
		if (!fh->started) {
			fh->started = true;
			++gdev->active_streams;
		}
		WRITE_ONCE(gdev->ctrl->req_min_interval_ms, interval_ms);
		smp_store_release(&gdev->ctrl->stream_state, QIV_GNSS_STATE_RUNNING);
		qiv_bus_ring_doorbell(gdev->qdev);
		mutex_unlock(&gdev->lock);
		return 0;
	}
	case QIV_GNSS_IOC_STOP:
		mutex_lock(&gdev->lock);
		if (fh->started) {
			fh->started = false;
			if (gdev->active_streams > 0)
				--gdev->active_streams;
			if (gdev->active_streams == 0) {
				smp_store_release(&gdev->ctrl->stream_state, QIV_GNSS_STATE_STOPPED);
				qiv_bus_ring_doorbell(gdev->qdev);
				wake_up_interruptible(&gdev->wq);
			}
		}
		mutex_unlock(&gdev->lock);
		return 0;
	case QIV_GNSS_IOC_GET_FIX: {
		struct QivGnssFix fix;
		int ret;

		ret = qiv_gnss_read_fix_seqlock(gdev, &fix);
		if (ret)
			return ret;
		if (copy_to_user((void __user *)arg, &fix, sizeof(fix)))
			return -EFAULT;
		return 0;
	}
	case QIV_GNSS_IOC_WAIT_FIX: {
		struct QivGnssWaitReq req;
		u32 timeout_ms;
		long wrc;
		int ret;

		if (copy_from_user(&req, (const void __user *)arg, sizeof(req)))
			return -EFAULT;

		timeout_ms = clamp_t(u32, req.timeout_ms, QIV_GNSS_MIN_WAIT_MS, QIV_GNSS_MAX_WAIT_MS);
		wrc = wait_event_interruptible_timeout(
			gdev->wq,
			atomic_read(&gdev->removing) ||
			READ_ONCE(gdev->ctrl->stream_state) != QIV_GNSS_STATE_RUNNING ||
			qiv_gnss_has_newer_fix(gdev, req.last_seq),
			msecs_to_jiffies(timeout_ms));
		if (wrc < 0)
			return -ERESTARTSYS;
		if (atomic_read(&gdev->removing))
			return -ENODEV;
		if (READ_ONCE(gdev->ctrl->stream_state) != QIV_GNSS_STATE_RUNNING)
			return -ECANCELED;
		if (wrc == 0 && !qiv_gnss_has_newer_fix(gdev, req.last_seq))
			return -ETIMEDOUT;

		ret = qiv_gnss_read_fix_seqlock(gdev, &req.out_fix);
		if (ret)
			return ret;
		if (copy_to_user((void __user *)arg, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qiv_gnss_fops = {
	.owner          = THIS_MODULE,
	.open           = qiv_gnss_open,
	.release        = qiv_gnss_release,
	.poll           = qiv_gnss_poll,
	.unlocked_ioctl = qiv_gnss_ioctl,
	.llseek         = noop_llseek,
};

static int qiv_gnss_probe(struct qiv_device *qdev)
{
	struct qiv_gnss_dev *gdev;
	int ret;

	gdev = kzalloc(sizeof(*gdev), GFP_KERNEL);
	if (!gdev)
		return -ENOMEM;

	gdev->qdev = qdev;
	mutex_init(&gdev->lock);
	init_waitqueue_head(&gdev->wq);
	atomic_set(&gdev->open_count, 0);
	atomic_set(&gdev->removing, 0);
	gdev->active_streams = 0;

	if (qdev->ring_size < QIV_GNSS_RING_SIZE || qdev->aux_size < QIV_GNSS_AUX_SIZE) {
		ret = -EINVAL;
		goto err_free;
	}

	gdev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	gdev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!gdev->ring_mem || !gdev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (gdev->ctrl->magic != QIV_GNSS_MAGIC ||
	    gdev->ctrl->version != QIV_GNSS_VERSION) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = request_irq(qdev->irq, qiv_gnss_irq, 0, "qiv_gnss", gdev);
	if (ret) {
		pr_err("qiv_gnss: request_irq(%d, gsi=%u) failed: %d\n",
		       qdev->irq, qdev->gsi, ret);
		goto err_unmap;
	}

	gdev->misc.minor = MISC_DYNAMIC_MINOR;
	gdev->misc.name = "qiv_gnss";
	gdev->misc.fops = &qiv_gnss_fops;
	gdev->misc.mode = 0660;

	g_qiv_gnss = gdev;
	ret = misc_register(&gdev->misc);
	if (ret) {
		g_qiv_gnss = NULL;
		goto err_irq;
	}

	smp_store_release(&gdev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, gdev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_gnss: ready (/dev/qiv_gnss, irq=%d)\n", qdev->irq);
	return 0;

err_irq:
	free_irq(qdev->irq, gdev);
err_unmap:
	if (gdev->ctrl)
		memunmap(gdev->ctrl);
	if (gdev->ring_mem)
		memunmap(gdev->ring_mem);
err_free:
	kfree(gdev);
	return ret;
}

static void qiv_gnss_remove(struct qiv_device *qdev)
{
	struct qiv_gnss_dev *gdev = dev_get_drvdata(&qdev->dev);
	int wait_ms = 0;

	if (!gdev)
		return;
	atomic_set(&gdev->removing, 1);
	g_qiv_gnss = NULL;
	smp_store_release(&gdev->ctrl->stream_state, QIV_GNSS_STATE_STOPPED);
	smp_store_release(&gdev->ctrl->guest_ready, 0u);
	qiv_bus_ring_doorbell(qdev);
	wake_up_interruptible(&gdev->wq);
	qiv_bus_set_device_ready(qdev, false);
	free_irq(qdev->irq, gdev);
	misc_deregister(&gdev->misc);
	while (atomic_read(&gdev->open_count) > 0 && wait_ms < 2000) {
		msleep(5);
		wait_ms += 5;
	}
	memunmap(gdev->ctrl);
	memunmap(gdev->ring_mem);
	kfree(gdev);
}

static struct qiv_driver qiv_gnss_driver = {
	.driver = {
		.name = "qiv_gnss",
	},
	.device_id = QIV_DEV_GNSS,
	.probe     = qiv_gnss_probe,
	.remove    = qiv_gnss_remove,
};

static int __init qiv_gnss_init(void)
{
	return qiv_register_driver(&qiv_gnss_driver);
}
device_initcall(qiv_gnss_init);
