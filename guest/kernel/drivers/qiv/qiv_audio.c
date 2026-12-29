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
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <qiv/abi/qiv_audio_abi.h>

struct qiv_audio_dev {
	struct qiv_device *qdev;
	void *ring_mem;
	struct QivAudioControlPage *ctrl;
	struct qiv_ring_view g2h_ring;
	struct qiv_ring_view h2g_ring;
	bool has_capture;
	bool irq_registered;
	struct miscdevice misc;
	struct mutex state_lock;
	struct mutex write_lock;
	struct mutex read_lock;
	wait_queue_head_t capture_wq;
	u8 write_staging[4096];
	u8 read_staging[4096];
	int playback_users;
	int capture_users;
	struct kref refcount;
	atomic_t removing;
};

struct qiv_audio_fh {
	struct qiv_audio_dev *adev;
	bool playback_active;
	bool capture_active;
};

static DEFINE_MUTEX(g_qiv_audio_lock);
static struct qiv_audio_dev *g_qiv_audio;

static void qiv_audio_dev_release(struct kref *kref)
{
	struct qiv_audio_dev *adev = container_of(kref, struct qiv_audio_dev, refcount);

	if (adev->ctrl)
		memunmap(adev->ctrl);
	if (adev->ring_mem)
		memunmap(adev->ring_mem);
	kfree(adev);
}

static irqreturn_t qiv_audio_irq(int irq, void *dev_id)
{
	struct qiv_audio_dev *adev = dev_id;

	if (adev)
		wake_up_interruptible(&adev->capture_wq);
	return IRQ_HANDLED;
}

static void qiv_audio_set_playback_active(struct qiv_audio_fh *fh, bool active)
{
	struct qiv_audio_dev *adev = fh->adev;

	mutex_lock(&adev->state_lock);
	if (active) {
		if (!fh->playback_active) {
			fh->playback_active = true;
			++adev->playback_users;
			smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_RUNNING);
			qiv_bus_ring_doorbell(adev->qdev);
		} else if (smp_load_acquire(&adev->ctrl->stream_state) != QIV_AUDIO_STATE_RUNNING) {
			smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_RUNNING);
			qiv_bus_ring_doorbell(adev->qdev);
		}
	} else if (fh->playback_active) {
		fh->playback_active = false;
		if (adev->playback_users > 0)
			--adev->playback_users;
		if (adev->playback_users == 0) {
			smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_STOPPED);
			qiv_bus_ring_doorbell(adev->qdev);
		}
	}
	mutex_unlock(&adev->state_lock);
}

static void qiv_audio_ensure_playback_active(struct qiv_audio_fh *fh)
{
	qiv_audio_set_playback_active(fh, true);
}

static void qiv_audio_set_capture_active(struct qiv_audio_fh *fh, bool active)
{
	struct qiv_audio_dev *adev = fh->adev;

	if (!adev->has_capture)
		return;
	mutex_lock(&adev->state_lock);
	if (active) {
		if (!fh->capture_active) {
			bool starting_fresh = (adev->capture_users == 0);

			fh->capture_active = true;
			++adev->capture_users;
			if (starting_fresh && adev->h2g_ring.hdr) {
				/* Discard any stale bytes from a previous capture session before starting. */
				u32 w = smp_load_acquire(&adev->h2g_ring.hdr->write_idx);
				smp_store_release(&adev->h2g_ring.hdr->read_idx, w);
			}
			smp_store_release(&adev->ctrl->capture_state, QIV_AUDIO_STATE_RUNNING);
			qiv_bus_ring_doorbell(adev->qdev);
		} else if (smp_load_acquire(&adev->ctrl->capture_state) != QIV_AUDIO_STATE_RUNNING) {
			smp_store_release(&adev->ctrl->capture_state, QIV_AUDIO_STATE_RUNNING);
			qiv_bus_ring_doorbell(adev->qdev);
		}
	} else if (fh->capture_active) {
		fh->capture_active = false;
		if (adev->capture_users > 0)
			--adev->capture_users;
		if (adev->capture_users == 0) {
			smp_store_release(&adev->ctrl->capture_state, QIV_AUDIO_STATE_STOPPED);
			qiv_bus_ring_doorbell(adev->qdev);
			wake_up_interruptible(&adev->capture_wq);
		}
	}
	mutex_unlock(&adev->state_lock);
}

static void qiv_audio_ensure_capture_active(struct qiv_audio_fh *fh)
{
	qiv_audio_set_capture_active(fh, true);
}

static int qiv_audio_open(struct inode *inode, struct file *filp)
{
	struct qiv_audio_dev *adev;
	struct qiv_audio_fh *fh;

	mutex_lock(&g_qiv_audio_lock);
	adev = g_qiv_audio;
	if (!adev || atomic_read(&adev->removing)) {
		mutex_unlock(&g_qiv_audio_lock);
		return -ENODEV;
	}
	kref_get(&adev->refcount);
	mutex_unlock(&g_qiv_audio_lock);

	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh) {
		kref_put(&adev->refcount, qiv_audio_dev_release);
		return -ENOMEM;
	}
	fh->adev = adev;
	filp->private_data = fh;
	return 0;
}

static int qiv_audio_release(struct inode *inode, struct file *filp)
{
	struct qiv_audio_fh *fh = filp->private_data;
	struct qiv_audio_dev *adev;

	if (!fh)
		return 0;
	adev = fh->adev;
	if (adev && adev->ctrl) {
		mutex_lock(&adev->state_lock);
		if (fh->playback_active) {
			fh->playback_active = false;
			if (adev->playback_users > 0)
				--adev->playback_users;
			if (adev->playback_users == 0) {
				smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_STOPPED);
				qiv_bus_ring_doorbell(adev->qdev);
			}
		}
		if (fh->capture_active) {
			fh->capture_active = false;
			if (adev->capture_users > 0)
				--adev->capture_users;
			if (adev->capture_users == 0) {
				/* Immediate host mic teardown even on audioserver crash / SIGKILL. */
				smp_store_release(&adev->ctrl->capture_state, QIV_AUDIO_STATE_STOPPED);
				qiv_bus_ring_doorbell(adev->qdev);
				wake_up_interruptible(&adev->capture_wq);
			}
		}
		mutex_unlock(&adev->state_lock);
	}
	filp->private_data = NULL;
	kfree(fh);
	if (adev)
		kref_put(&adev->refcount, qiv_audio_dev_release);
	return 0;
}

static ssize_t qiv_audio_read(struct file *filp, char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct qiv_audio_fh *fh = filp->private_data;
	struct qiv_audio_dev *adev = fh ? fh->adev : NULL;
	size_t total_read = 0;

	if (!adev || !ubuf || atomic_read(&adev->removing))
		return -ENODEV;
	if (!adev->has_capture)
		return -ENODEV;
	if (count == 0)
		return 0;
	if ((count % QIV_AUDIO_BYTES_PER_FRAME) != 0)
		return -EINVAL;

	if (mutex_lock_interruptible(&adev->read_lock))
		return -ERESTARTSYS;

	qiv_audio_ensure_capture_active(fh);

	while (total_read < count) {
		size_t want = min_t(size_t, count - total_read, sizeof(adev->read_staging));
		size_t got;

		want -= (want % QIV_AUDIO_BYTES_PER_FRAME);
		if (want == 0)
			break;

		while (qiv_ring_readable(&adev->h2g_ring) < QIV_AUDIO_BYTES_PER_FRAME) {
			long wrc;

			if (filp->f_flags & O_NONBLOCK) {
				mutex_unlock(&adev->read_lock);
				return total_read > 0 ? (ssize_t)total_read : -EAGAIN;
			}
			if (atomic_read(&adev->removing)) {
				mutex_unlock(&adev->read_lock);
				return total_read > 0 ? (ssize_t)total_read : -ENODEV;
			}

			/* Dekker sleep flag checked by host SpscRingView::push() -> raise_device_irq(). */
			smp_store_release(&adev->h2g_ring.hdr->host_sleeping, 1u);
			smp_mb();
			if (qiv_ring_readable(&adev->h2g_ring) >= QIV_AUDIO_BYTES_PER_FRAME) {
				smp_store_release(&adev->h2g_ring.hdr->host_sleeping, 0u);
				break;
			}
			wrc = wait_event_interruptible_timeout(
				adev->capture_wq,
				atomic_read(&adev->removing) ||
				qiv_ring_readable(&adev->h2g_ring) >= QIV_AUDIO_BYTES_PER_FRAME ||
				smp_load_acquire(&adev->ctrl->capture_state) != QIV_AUDIO_STATE_RUNNING,
				msecs_to_jiffies(250));
			smp_store_release(&adev->h2g_ring.hdr->host_sleeping, 0u);

			if (wrc < 0) {
				mutex_unlock(&adev->read_lock);
				return total_read > 0 ? (ssize_t)total_read : -ERESTARTSYS;
			}
			if (atomic_read(&adev->removing)) {
				mutex_unlock(&adev->read_lock);
				return total_read > 0 ? (ssize_t)total_read : -ENODEV;
			}
			if (wrc == 0 && qiv_ring_readable(&adev->h2g_ring) < QIV_AUDIO_BYTES_PER_FRAME) {
				mutex_unlock(&adev->read_lock);
				return total_read > 0 ? (ssize_t)total_read : -ETIMEDOUT;
			}
			if (smp_load_acquire(&adev->ctrl->capture_state) != QIV_AUDIO_STATE_RUNNING &&
			    qiv_ring_readable(&adev->h2g_ring) < QIV_AUDIO_BYTES_PER_FRAME) {
				mutex_unlock(&adev->read_lock);
				return (ssize_t)total_read;
			}
		}

		/* Ensure we only pop whole 4-byte stereo S16_LE frames. */
		{
			u32 avail = qiv_ring_readable(&adev->h2g_ring);
			size_t aligned_want = min_t(size_t, want, (size_t)(avail - (avail % QIV_AUDIO_BYTES_PER_FRAME)));

			if (aligned_want == 0)
				continue;
			got = qiv_ring_pop(&adev->h2g_ring, adev->read_staging, aligned_want);
		}
		if (got == 0)
			continue;

		if (copy_to_user(ubuf + total_read, adev->read_staging, got)) {
			mutex_unlock(&adev->read_lock);
			return total_read > 0 ? (ssize_t)total_read : -EFAULT;
		}
		total_read += got;
	}

	mutex_unlock(&adev->read_lock);
	return (ssize_t)total_read;
}

static ssize_t qiv_audio_write(struct file *filp, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct qiv_audio_fh *fh = filp->private_data;
	struct qiv_audio_dev *adev = fh ? fh->adev : NULL;
	size_t written = 0;

	if (!adev || !ubuf || atomic_read(&adev->removing))
		return -EINVAL;
	if (count == 0)
		return 0;
	if ((count % QIV_AUDIO_BYTES_PER_FRAME) != 0)
		return -EINVAL;

	if (mutex_lock_interruptible(&adev->write_lock))
		return -ERESTARTSYS;

	qiv_audio_ensure_playback_active(fh);

	while (written < count) {
		size_t chunk = min_t(size_t, count - written, sizeof(adev->write_staging));
		bool should_ring = false;
		int retries = 0;

		if (copy_from_user(adev->write_staging, ubuf + written, chunk)) {
			mutex_unlock(&adev->write_lock);
			return written > 0 ? (ssize_t)written : -EFAULT;
		}

		while (!qiv_ring_push(&adev->g2h_ring, adev->write_staging, chunk, &should_ring)) {
			if (filp->f_flags & O_NONBLOCK) {
				mutex_unlock(&adev->write_lock);
				return written > 0 ? (ssize_t)written : -EAGAIN;
			}
			qiv_bus_ring_doorbell(adev->qdev);
			if (++retries > 500) {
				mutex_unlock(&adev->write_lock);
				return written > 0 ? (ssize_t)written : -ETIMEDOUT;
			}
			if (msleep_interruptible(2)) {
				mutex_unlock(&adev->write_lock);
				return written > 0 ? (ssize_t)written : -ERESTARTSYS;
			}
		}

		if (should_ring)
			qiv_bus_ring_doorbell(adev->qdev);
		written += chunk;
	}

	mutex_unlock(&adev->write_lock);
	return (ssize_t)written;
}

static long qiv_audio_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qiv_audio_fh *fh = filp->private_data;
	struct qiv_audio_dev *adev = fh ? fh->adev : NULL;
	int retries = 0;

	if (!adev || !adev->ctrl || atomic_read(&adev->removing))
		return -ENODEV;

	switch (cmd) {
	case QIV_AUDIO_IOC_START:
		qiv_audio_set_playback_active(fh, true);
		return 0;
	case QIV_AUDIO_IOC_STOP:
		qiv_audio_set_playback_active(fh, false);
		return 0;
	case QIV_AUDIO_IOC_DRAIN:
		while (qiv_ring_readable(&adev->g2h_ring) > 0u && ++retries < 250) {
			qiv_bus_ring_doorbell(adev->qdev);
			if (msleep_interruptible(2))
				return -ERESTARTSYS;
		}
		return 0;
	case QIV_AUDIO_IOC_CAPTURE_START:
		if (!adev->has_capture)
			return -ENODEV;
		qiv_audio_set_capture_active(fh, true);
		return 0;
	case QIV_AUDIO_IOC_CAPTURE_STOP:
		if (!adev->has_capture)
			return -ENODEV;
		qiv_audio_set_capture_active(fh, false);
		return 0;
	case QIV_AUDIO_IOC_GET_PERIOD: {
		u32 period = smp_load_acquire(&adev->ctrl->period_frames);

		if (period == 0u)
			period = 480u;
		if (copy_to_user((void __user *)arg, &period, sizeof(period)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qiv_audio_fops = {
	.owner          = THIS_MODULE,
	.open           = qiv_audio_open,
	.release        = qiv_audio_release,
	.read           = qiv_audio_read,
	.write          = qiv_audio_write,
	.unlocked_ioctl = qiv_audio_ioctl,
	.llseek         = noop_llseek,
};

static int qiv_audio_probe(struct qiv_device *qdev)
{
	struct qiv_audio_dev *adev;
	u64 g_start, g_end;
	int ret;

	if (qdev->aux_size < sizeof(struct QivAudioControlPage) ||
	    qdev->ring_size < sizeof(struct QivRingHeader))
		return -EINVAL;

	adev = kzalloc(sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	adev->qdev = qdev;
	mutex_init(&adev->state_lock);
	mutex_init(&adev->write_lock);
	mutex_init(&adev->read_lock);
	init_waitqueue_head(&adev->capture_wq);
	kref_init(&adev->refcount);
	atomic_set(&adev->removing, 0);

	adev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	adev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!adev->ring_mem || !adev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (adev->ctrl->magic != QIV_AUDIO_MAGIC ||
	    adev->ctrl->version != QIV_AUDIO_VERSION ||
	    (u64)adev->ctrl->g2h_ring_offset > qdev->ring_size ||
	    (u64)adev->ctrl->g2h_ring_size > qdev->ring_size - adev->ctrl->g2h_ring_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&adev->g2h_ring,
			      (u8 *)adev->ring_mem + adev->ctrl->g2h_ring_offset,
			      adev->ctrl->g2h_ring_size);
	if (ret)
		goto err_unmap;

	g_start = adev->ctrl->g2h_ring_offset;
	g_end = g_start + adev->ctrl->g2h_ring_size;

	if ((adev->ctrl->features & QIV_AUDIO_FEAT_CAPTURE) &&
	    adev->ctrl->h2g_ring_size > sizeof(struct QivRingHeader)) {
		u64 h_start = adev->ctrl->h2g_ring_offset;
		u64 h_size = adev->ctrl->h2g_ring_size;
		u64 h_end;

		if (h_start > qdev->ring_size || h_size > qdev->ring_size - h_start) {
			ret = -EINVAL;
			goto err_unmap;
		}
		h_end = h_start + h_size;
		if (g_start < h_end && h_start < g_end) {
			ret = -EINVAL;
			goto err_unmap;
		}
		ret = qiv_ring_attach(&adev->h2g_ring,
				      (u8 *)adev->ring_mem + h_start,
				      (size_t)h_size);
		if (ret)
			goto err_unmap;

		ret = request_irq(qdev->irq, qiv_audio_irq, 0, "qiv_audio", adev);
		if (ret) {
			pr_err("qiv_audio: request_irq(%d, gsi=%u) failed: %d\n",
			       qdev->irq, qdev->gsi, ret);
			goto err_unmap;
		}
		adev->irq_registered = true;
		adev->has_capture = true;
	}

	adev->misc.minor = MISC_DYNAMIC_MINOR;
	adev->misc.name = "qiv_audio";
	adev->misc.fops = &qiv_audio_fops;
	adev->misc.mode = 0660;

	mutex_lock(&g_qiv_audio_lock);
	g_qiv_audio = adev;
	mutex_unlock(&g_qiv_audio_lock);
	ret = misc_register(&adev->misc);
	if (ret) {
		mutex_lock(&g_qiv_audio_lock);
		g_qiv_audio = NULL;
		mutex_unlock(&g_qiv_audio_lock);
		goto err_irq;
	}

	smp_store_release(&adev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, adev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_audio: ready (/dev/qiv_audio 48kHz stereo PCM, capture=%d, irq=%d)\n",
		adev->has_capture ? 1 : 0, adev->irq_registered ? qdev->irq : -1);
	return 0;

err_irq:
	if (adev->irq_registered)
		free_irq(qdev->irq, adev);
err_unmap:
	kref_put(&adev->refcount, qiv_audio_dev_release);
	return ret;
}

static void qiv_audio_remove(struct qiv_device *qdev)
{
	struct qiv_audio_dev *adev = dev_get_drvdata(&qdev->dev);

	if (!adev)
		return;
	mutex_lock(&g_qiv_audio_lock);
	atomic_set(&adev->removing, 1);
	g_qiv_audio = NULL;
	mutex_unlock(&g_qiv_audio_lock);
	smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_STOPPED);
	if (adev->has_capture)
		smp_store_release(&adev->ctrl->capture_state, QIV_AUDIO_STATE_STOPPED);
	smp_store_release(&adev->ctrl->guest_ready, 0u);
	qiv_bus_ring_doorbell(qdev);
	wake_up_interruptible(&adev->capture_wq);
	qiv_bus_set_device_ready(qdev, false);
	if (adev->irq_registered)
		free_irq(qdev->irq, adev);
	misc_deregister(&adev->misc);
	/* Final device reference release; open fds safely keep adev mapped until close(). */
	kref_put(&adev->refcount, qiv_audio_dev_release);
}

static struct qiv_driver qiv_audio_driver = {
	.driver = {
		.name = "qiv_audio",
	},
	.device_id = QIV_DEV_AUDIO,
	.probe     = qiv_audio_probe,
	.remove    = qiv_audio_remove,
};

static int __init qiv_audio_init(void)
{
	return qiv_register_driver(&qiv_audio_driver);
}
device_initcall(qiv_audio_init);
