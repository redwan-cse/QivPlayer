// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <qiv/abi/qiv_adb_abi.h>

#define QIV_ADB_IO_CHUNK 65536u

struct qiv_adb_dev {
	struct qiv_device *qdev;
	struct miscdevice miscdev;
	void *ring_mem;
	struct QivAdbControlPage *ctrl;
	struct qiv_ring_view tx_ring; /* guest -> host */
	struct qiv_ring_view rx_ring; /* host -> guest */
	wait_queue_head_t wq;
	struct mutex read_lock;
	struct mutex write_lock;
	atomic_t open_count;
	u32 eof_session;
	u8 *rx_bounce;
	u8 *tx_bounce;
};

struct qiv_adb_fh {
	struct qiv_adb_dev *adev;
	u32 session_id;
	bool bound;
};

static struct qiv_adb_dev *g_qiv_adb_dev;

static bool qiv_adb_has_new_session(const struct qiv_adb_dev *adev)
{
	u32 connected = smp_load_acquire(&adev->ctrl->host_connected);
	u32 session = smp_load_acquire(&adev->ctrl->host_session_id);

	return connected != 0u && session != adev->eof_session;
}

static bool qiv_adb_session_ended(const struct qiv_adb_fh *fh)
{
	const struct qiv_adb_dev *adev = fh->adev;
	u32 connected = smp_load_acquire(&adev->ctrl->host_connected);
	u32 session = smp_load_acquire(&adev->ctrl->host_session_id);

	return connected == 0u || session != fh->session_id;
}

static irqreturn_t qiv_adb_irq(int irq, void *dev_id)
{
	struct qiv_adb_dev *adev = dev_id;

	wake_up_interruptible_all(&adev->wq);
	return IRQ_HANDLED;
}

static int qiv_adb_open(struct inode *inode, struct file *file)
{
	struct qiv_adb_dev *adev = g_qiv_adb_dev;
	struct qiv_adb_fh *fh;

	if (!adev)
		return -ENODEV;
	if (atomic_cmpxchg(&adev->open_count, 0, 1) != 0)
		return -EBUSY;

	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh) {
		atomic_set(&adev->open_count, 0);
		return -ENOMEM;
	}
	fh->adev = adev;
	fh->session_id = 0;
	fh->bound = false;
	file->private_data = fh;

	smp_store_release(&adev->ctrl->guest_ready, 1u);
	return 0;
}

static int qiv_adb_release(struct inode *inode, struct file *file)
{
	struct qiv_adb_fh *fh = file->private_data;
	struct qiv_adb_dev *adev;

	if (!fh)
		return 0;
	adev = fh->adev;
	smp_store_release(&adev->ctrl->guest_ready, 0u);
	kfree(fh);
	atomic_set(&adev->open_count, 0);
	return 0;
}

static ssize_t qiv_adb_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct qiv_adb_fh *fh = file->private_data;
	struct qiv_adb_dev *adev = fh->adev;
	size_t chunk, got;
	u32 avail = 0;
	int ret;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&adev->read_lock))
		return -ERESTARTSYS;

	if (!fh->bound) {
		if ((file->f_flags & O_NONBLOCK) && !qiv_adb_has_new_session(adev)) {
			mutex_unlock(&adev->read_lock);
			return -EAGAIN;
		}
		ret = wait_event_interruptible(adev->wq, qiv_adb_has_new_session(adev));
		if (ret) {
			mutex_unlock(&adev->read_lock);
			return ret;
		}
		fh->session_id = smp_load_acquire(&adev->ctrl->host_session_id);
		{
			/* Advance past any unread tail bytes left by a previous disconnected session. */
			u32 rx_start = smp_load_acquire(&adev->ctrl->session_rx_start);
			u32 cur_r = READ_ONCE(adev->rx_ring.hdr->read_idx);
			if ((s32)(rx_start - cur_r) > 0) {
				smp_store_release(&adev->rx_ring.hdr->read_idx, rx_start);
				smp_mb();
				if (READ_ONCE(adev->rx_ring.hdr->host_sleeping) != 0u)
					qiv_bus_ring_doorbell(adev->qdev);
			}
		}
		smp_store_release(&fh->bound, true);
		smp_store_release(&adev->ctrl->guest_session_ack, fh->session_id);
	}

	/*
	 * Snapshot rx_ring write_idx and re-verify host_session_id AFTER the snapshot.
	 * Because the host increments host_session_id (release) before writing any
	 * bytes for the next session, a matching host_session_id guarantees every
	 * byte in [cur_r, snap_w) belongs strictly to fh->session_id and never
	 * crosses into the next session's framing.
	 */
	for (;;) {
		u32 cur_r, snap_w;

		if (smp_load_acquire(&adev->ctrl->host_session_id) != fh->session_id) {
			adev->eof_session = fh->session_id;
			mutex_unlock(&adev->read_lock);
			return 0; /* Clean EOF without consuming next-session bytes */
		}

		cur_r = READ_ONCE(adev->rx_ring.hdr->read_idx);
		snap_w = smp_load_acquire(&adev->rx_ring.hdr->write_idx);

		/* Re-verify session ID after reading snap_w to close the pop-boundary TOCTOU. */
		if (smp_load_acquire(&adev->ctrl->host_session_id) != fh->session_id) {
			adev->eof_session = fh->session_id;
			mutex_unlock(&adev->read_lock);
			return 0;
		}

		avail = snap_w - cur_r;
		if (avail > adev->rx_ring.capacity)
			avail = 0;
		if (avail > 0)
			break;

		if (qiv_adb_session_ended(fh)) {
			adev->eof_session = fh->session_id;
			mutex_unlock(&adev->read_lock);
			return 0; /* Clean EOF on host TCP disconnect */
		}
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&adev->read_lock);
			return -EAGAIN;
		}
		ret = wait_event_interruptible(adev->wq,
					       qiv_ring_readable(&adev->rx_ring) > 0 ||
					       qiv_adb_session_ended(fh));
		if (ret) {
			mutex_unlock(&adev->read_lock);
			return ret;
		}
	}

	chunk = min_t(size_t, count, QIV_ADB_IO_CHUNK);
	chunk = min_t(size_t, chunk, avail);
	got = qiv_ring_pop(&adev->rx_ring, adev->rx_bounce, chunk);

	/* Wake host if it was backpressured waiting for rx_ring space. */
	smp_mb();
	if (READ_ONCE(adev->rx_ring.hdr->host_sleeping) != 0u)
		qiv_bus_ring_doorbell(adev->qdev);

	if (got > 0 && copy_to_user(buf, adev->rx_bounce, got)) {
		mutex_unlock(&adev->read_lock);
		return -EFAULT;
	}

	mutex_unlock(&adev->read_lock);
	return (ssize_t)got;
}

static ssize_t qiv_adb_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct qiv_adb_fh *fh = file->private_data;
	struct qiv_adb_dev *adev = fh->adev;
	size_t written = 0;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&adev->write_lock))
		return -ERESTARTSYS;

	while (written < count) {
		size_t chunk;
		bool should_ring = false;
		bool bound = smp_load_acquire(&fh->bound);
		u32 sid = READ_ONCE(fh->session_id);

		if (smp_load_acquire(&adev->ctrl->host_connected) == 0u ||
		    (bound && smp_load_acquire(&adev->ctrl->host_session_id) != sid)) {
			mutex_unlock(&adev->write_lock);
			return written > 0 ? (ssize_t)written : -EPIPE;
		}

		chunk = min_t(size_t, count - written, QIV_ADB_IO_CHUNK);
		if (qiv_ring_writable(&adev->tx_ring) == 0) {
			if (file->f_flags & O_NONBLOCK) {
				mutex_unlock(&adev->write_lock);
				return written > 0 ? (ssize_t)written : -EAGAIN;
			}
			/* Ring doorbell in case host fell asleep, then wait briefly for drain. */
			qiv_bus_ring_doorbell(adev->qdev);
			if (wait_event_interruptible_timeout(
				    adev->wq,
				    qiv_ring_writable(&adev->tx_ring) > 0 ||
				    smp_load_acquire(&adev->ctrl->host_connected) == 0u,
				    msecs_to_jiffies(5)) < 0) {
				mutex_unlock(&adev->write_lock);
				return written > 0 ? (ssize_t)written : -ERESTARTSYS;
			}
			continue;
		}

		chunk = min_t(size_t, chunk, qiv_ring_writable(&adev->tx_ring));
		if (copy_from_user(adev->tx_bounce, buf + written, chunk)) {
			mutex_unlock(&adev->write_lock);
			return written > 0 ? (ssize_t)written : -EFAULT;
		}

		if (qiv_ring_push(&adev->tx_ring, adev->tx_bounce, chunk, &should_ring)) {
			written += chunk;
			if (should_ring)
				qiv_bus_ring_doorbell(adev->qdev);
		}
	}

	mutex_unlock(&adev->write_lock);
	return (ssize_t)written;
}

static __poll_t qiv_adb_poll(struct file *file, poll_table *wait)
{
	struct qiv_adb_fh *fh = file->private_data;
	struct qiv_adb_dev *adev = fh->adev;
	__poll_t mask = 0;

	poll_wait(file, &adev->wq, wait);

	if (!smp_load_acquire(&fh->bound)) {
		if (qiv_adb_has_new_session(adev))
			mask |= EPOLLIN | EPOLLRDNORM;
	} else if (smp_load_acquire(&adev->ctrl->host_session_id) != READ_ONCE(fh->session_id)) {
		mask |= EPOLLIN | EPOLLHUP;
	} else {
		if (qiv_ring_readable(&adev->rx_ring) > 0)
			mask |= EPOLLIN | EPOLLRDNORM;
		else if (qiv_adb_session_ended(fh))
			mask |= EPOLLIN | EPOLLHUP;
		if (!qiv_adb_session_ended(fh) && qiv_ring_writable(&adev->tx_ring) > 0)
			mask |= EPOLLOUT | EPOLLWRNORM;
	}
	return mask;
}

static const struct file_operations qiv_adb_fops = {
	.owner   = THIS_MODULE,
	.open    = qiv_adb_open,
	.release = qiv_adb_release,
	.read    = qiv_adb_read,
	.write   = qiv_adb_write,
	.poll    = qiv_adb_poll,
	.llseek  = noop_llseek,
};

static int qiv_adb_probe(struct qiv_device *qdev)
{
	struct qiv_adb_dev *adev;
	int ret;

	adev = kzalloc(sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	adev->qdev = qdev;
	init_waitqueue_head(&adev->wq);
	mutex_init(&adev->read_lock);
	mutex_init(&adev->write_lock);
	atomic_set(&adev->open_count, 0);

	adev->rx_bounce = kmalloc(QIV_ADB_IO_CHUNK, GFP_KERNEL);
	adev->tx_bounce = kmalloc(QIV_ADB_IO_CHUNK, GFP_KERNEL);
	if (!adev->rx_bounce || !adev->tx_bounce) {
		ret = -ENOMEM;
		goto err_free;
	}

	adev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	adev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!adev->ring_mem || !adev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (adev->ctrl->magic != QIV_ADB_MAGIC || adev->ctrl->version != QIV_ADB_VERSION) {
		ret = -EINVAL;
		goto err_unmap;
	}

	if ((u64)adev->ctrl->tx_ring_offset > qdev->ring_size ||
	    (u64)adev->ctrl->tx_ring_size > qdev->ring_size - adev->ctrl->tx_ring_offset ||
	    (u64)adev->ctrl->rx_ring_offset > qdev->ring_size ||
	    (u64)adev->ctrl->rx_ring_size > qdev->ring_size - adev->ctrl->rx_ring_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&adev->tx_ring,
			      (u8 *)adev->ring_mem + adev->ctrl->tx_ring_offset,
			      adev->ctrl->tx_ring_size);
	if (ret)
		goto err_unmap;

	ret = qiv_ring_attach(&adev->rx_ring,
			      (u8 *)adev->ring_mem + adev->ctrl->rx_ring_offset,
			      adev->ctrl->rx_ring_size);
	if (ret)
		goto err_unmap;

	ret = request_irq(qdev->irq, qiv_adb_irq, 0, "qiv_adb", adev);
	if (ret) {
		pr_err("qiv_adb: request_irq(%d, gsi=%u) failed: %d\n", qdev->irq, qdev->gsi, ret);
		goto err_unmap;
	}

	adev->miscdev.minor = MISC_DYNAMIC_MINOR;
	adev->miscdev.name = "qiv_adb";
	adev->miscdev.fops = &qiv_adb_fops;
	adev->miscdev.mode = 0660;

	g_qiv_adb_dev = adev;
	ret = misc_register(&adev->miscdev);
	if (ret) {
		g_qiv_adb_dev = NULL;
		goto err_irq;
	}

	dev_set_drvdata(&qdev->dev, adev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_adb: registered /dev/qiv_adb (2 MiB shmem ring, irq=%d)\n", qdev->irq);
	return 0;

err_irq:
	free_irq(qdev->irq, adev);
err_unmap:
	if (adev->ctrl)
		memunmap(adev->ctrl);
	if (adev->ring_mem)
		memunmap(adev->ring_mem);
err_free:
	kfree(adev->rx_bounce);
	kfree(adev->tx_bounce);
	kfree(adev);
	return ret;
}

static void qiv_adb_remove(struct qiv_device *qdev)
{
	struct qiv_adb_dev *adev = dev_get_drvdata(&qdev->dev);

	if (!adev)
		return;
	qiv_bus_set_device_ready(qdev, false);
	misc_deregister(&adev->miscdev);
	g_qiv_adb_dev = NULL;
	free_irq(qdev->irq, adev);
	memunmap(adev->ctrl);
	memunmap(adev->ring_mem);
	kfree(adev->rx_bounce);
	kfree(adev->tx_bounce);
	kfree(adev);
}

static struct qiv_driver qiv_adb_driver = {
	.driver = {
		.name = "qiv_adb",
	},
	.device_id = QIV_DEV_ADB,
	.probe     = qiv_adb_probe,
	.remove    = qiv_adb_remove,
};

static int __init qiv_adb_init(void)
{
	return qiv_register_driver(&qiv_adb_driver);
}
device_initcall(qiv_adb_init);
