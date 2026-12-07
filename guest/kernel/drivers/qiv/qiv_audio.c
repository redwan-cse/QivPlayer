// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <qiv/abi/qiv_audio_abi.h>

struct qiv_audio_dev {
	struct qiv_device *qdev;
	void *ring_mem;
	struct QivAudioControlPage *ctrl;
	struct qiv_ring_view g2h_ring;
	struct miscdevice misc;
	struct mutex lock;
	u8 staging[4096];
	atomic_t open_count;
};

static struct qiv_audio_dev *g_qiv_audio;

static int qiv_audio_open(struct inode *inode, struct file *filp)
{
	struct qiv_audio_dev *adev = g_qiv_audio;

	if (!adev)
		return -ENODEV;
	filp->private_data = adev;
	atomic_inc(&adev->open_count);
	return 0;
}

static int qiv_audio_release(struct inode *inode, struct file *filp)
{
	struct qiv_audio_dev *adev = filp->private_data;

	if (!adev)
		return 0;
	if (atomic_dec_and_test(&adev->open_count)) {
		smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_STOPPED);
		qiv_bus_ring_doorbell(adev->qdev);
	}
	return 0;
}

static ssize_t qiv_audio_write(struct file *filp, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct qiv_audio_dev *adev = filp->private_data;
	size_t written = 0;

	if (!adev || !ubuf)
		return -EINVAL;
	if (count == 0)
		return 0;
	if ((count % QIV_AUDIO_BYTES_PER_FRAME) != 0)
		return -EINVAL;

	if (mutex_lock_interruptible(&adev->lock))
		return -ERESTARTSYS;

	if (smp_load_acquire(&adev->ctrl->stream_state) != QIV_AUDIO_STATE_RUNNING) {
		smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_RUNNING);
		qiv_bus_ring_doorbell(adev->qdev);
	}

	while (written < count) {
		size_t chunk = min_t(size_t, count - written, sizeof(adev->staging));
		bool should_ring = false;
		int retries = 0;

		if (copy_from_user(adev->staging, ubuf + written, chunk)) {
			mutex_unlock(&adev->lock);
			return written > 0 ? (ssize_t)written : -EFAULT;
		}

		while (!qiv_ring_push(&adev->g2h_ring, adev->staging, chunk, &should_ring)) {
			if (filp->f_flags & O_NONBLOCK) {
				mutex_unlock(&adev->lock);
				return written > 0 ? (ssize_t)written : -EAGAIN;
			}
			qiv_bus_ring_doorbell(adev->qdev);
			if (++retries > 500) {
				mutex_unlock(&adev->lock);
				return written > 0 ? (ssize_t)written : -ETIMEDOUT;
			}
			if (msleep_interruptible(2)) {
				mutex_unlock(&adev->lock);
				return written > 0 ? (ssize_t)written : -ERESTARTSYS;
			}
		}

		if (should_ring)
			qiv_bus_ring_doorbell(adev->qdev);
		written += chunk;
	}

	mutex_unlock(&adev->lock);
	return (ssize_t)written;
}

static long qiv_audio_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qiv_audio_dev *adev = filp->private_data;
	int retries = 0;

	if (!adev)
		return -ENODEV;

	switch (cmd) {
	case QIV_AUDIO_IOC_START:
		smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_RUNNING);
		qiv_bus_ring_doorbell(adev->qdev);
		return 0;
	case QIV_AUDIO_IOC_STOP:
		smp_store_release(&adev->ctrl->stream_state, QIV_AUDIO_STATE_STOPPED);
		qiv_bus_ring_doorbell(adev->qdev);
		return 0;
	case QIV_AUDIO_IOC_DRAIN:
		while (qiv_ring_readable(&adev->g2h_ring) > 0u && ++retries < 250) {
			qiv_bus_ring_doorbell(adev->qdev);
			if (msleep_interruptible(2))
				return -ERESTARTSYS;
		}
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qiv_audio_fops = {
	.owner          = THIS_MODULE,
	.open           = qiv_audio_open,
	.release        = qiv_audio_release,
	.write          = qiv_audio_write,
	.unlocked_ioctl = qiv_audio_ioctl,
	.llseek         = noop_llseek,
};

static int qiv_audio_probe(struct qiv_device *qdev)
{
	struct qiv_audio_dev *adev;
	int ret;

	adev = kzalloc(sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	adev->qdev = qdev;
	mutex_init(&adev->lock);
	atomic_set(&adev->open_count, 0);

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

	adev->misc.minor = MISC_DYNAMIC_MINOR;
	adev->misc.name = "qiv_audio";
	adev->misc.fops = &qiv_audio_fops;
	adev->misc.mode = 0666;

	g_qiv_audio = adev;
	ret = misc_register(&adev->misc);
	if (ret) {
		g_qiv_audio = NULL;
		goto err_unmap;
	}

	smp_store_release(&adev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, adev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_audio: ready (/dev/qiv_audio 48kHz stereo PCM)\n");
	return 0;

err_unmap:
	if (adev->ctrl)
		memunmap(adev->ctrl);
	if (adev->ring_mem)
		memunmap(adev->ring_mem);
	kfree(adev);
	return ret;
}

static void qiv_audio_remove(struct qiv_device *qdev)
{
	struct qiv_audio_dev *adev = dev_get_drvdata(&qdev->dev);
	int wait_ms = 0;

	if (!adev)
		return;
	g_qiv_audio = NULL;
	smp_store_release(&adev->ctrl->guest_ready, 0u);
	qiv_bus_set_device_ready(qdev, false);
	misc_deregister(&adev->misc);
	while (atomic_read(&adev->open_count) > 0 && wait_ms < 2000) {
		msleep(5);
		wait_ms += 5;
	}
	memunmap(adev->ctrl);
	memunmap(adev->ring_mem);
	kfree(adev);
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
