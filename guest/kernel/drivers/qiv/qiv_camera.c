// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <qiv/abi/qiv_camera_abi.h>

struct qiv_camera_dev {
	struct qiv_device *qdev;
	void *ring_mem;
	struct QivCameraControlPage *ctrl;
	struct miscdevice misc;
	struct mutex lock;
	atomic_t open_count;
	int active_streams;
};

struct qiv_camera_fh {
	struct qiv_camera_dev *cdev;
	bool started;
};

static struct qiv_camera_dev *g_qiv_camera;

static int qiv_camera_open(struct inode *inode, struct file *filp)
{
	struct qiv_camera_dev *cdev = g_qiv_camera;
	struct qiv_camera_fh *fh;

	if (!cdev)
		return -ENODEV;
	fh = kzalloc(sizeof(*fh), GFP_KERNEL);
	if (!fh)
		return -ENOMEM;
	fh->cdev = cdev;
	fh->started = false;
	filp->private_data = fh;
	atomic_inc(&cdev->open_count);
	return 0;
}

static int qiv_camera_release(struct inode *inode, struct file *filp)
{
	struct qiv_camera_fh *fh = filp->private_data;
	struct qiv_camera_dev *cdev;

	if (!fh)
		return 0;
	cdev = fh->cdev;
	if (cdev && cdev->ctrl) {
		mutex_lock(&cdev->lock);
		if (fh->started) {
			fh->started = false;
			if (cdev->active_streams > 0)
				--cdev->active_streams;
			if (cdev->active_streams == 0) {
				/* Guarantee immediate host webcam release even on HAL crash / SIGKILL. */
				smp_store_release(&cdev->ctrl->stream_state, QIV_CAMERA_STATE_STOPPED);
				qiv_bus_ring_doorbell(cdev->qdev);
			}
		}
		mutex_unlock(&cdev->lock);
	}
	if (cdev)
		atomic_dec(&cdev->open_count);
	filp->private_data = NULL;
	kfree(fh);
	return 0;
}

static int qiv_camera_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct qiv_camera_fh *fh = filp->private_data;
	struct qiv_camera_dev *cdev = fh ? fh->cdev : NULL;
	unsigned long size;
	unsigned long offset;

	if (!cdev || !cdev->qdev)
		return -ENODEV;

	/* Frame ring is strictly read-only to guest userspace. */
	if (vma->vm_flags & VM_WRITE)
		return -EPERM;
	vma->vm_flags &= ~VM_MAYWRITE;

	size = vma->vm_end - vma->vm_start;
	if (size == 0)
		return -EINVAL;
	if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
		return -EINVAL;
	offset = vma->vm_pgoff << PAGE_SHIFT;
	if (offset >= cdev->qdev->ring_size || size > cdev->qdev->ring_size - offset)
		return -EINVAL;

	return remap_pfn_range(vma,
			       vma->vm_start,
			       (cdev->qdev->ring_gpa >> PAGE_SHIFT) + vma->vm_pgoff,
			       size,
			       vma->vm_page_prot);
}

static long qiv_camera_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qiv_camera_fh *fh = filp->private_data;
	struct qiv_camera_dev *cdev = fh ? fh->cdev : NULL;

	if (!cdev || !cdev->ctrl)
		return -ENODEV;

	switch (cmd) {
	case QIV_CAMERA_IOC_START: {
		struct QivCameraStartParams params;
		u32 req_w, req_h, req_fps;

		if (copy_from_user(&params, (const void __user *)arg, sizeof(params)))
			return -EFAULT;

		req_w = params.width ? min_t(u32, params.width, QIV_CAMERA_MAX_WIDTH) : QIV_CAMERA_MAX_WIDTH;
		req_h = params.height ? min_t(u32, params.height, QIV_CAMERA_MAX_HEIGHT) : QIV_CAMERA_MAX_HEIGHT;
		req_fps = params.fps ? min_t(u32, params.fps, 60u) : 30u;

		mutex_lock(&cdev->lock);
		if (!fh->started) {
			fh->started = true;
			++cdev->active_streams;
		}
		WRITE_ONCE(cdev->ctrl->camera_id, params.camera_id);
		WRITE_ONCE(cdev->ctrl->req_width, req_w);
		WRITE_ONCE(cdev->ctrl->req_height, req_h);
		WRITE_ONCE(cdev->ctrl->req_fps, req_fps);
		smp_store_release(&cdev->ctrl->stream_state, QIV_CAMERA_STATE_RUNNING);
		qiv_bus_ring_doorbell(cdev->qdev);
		mutex_unlock(&cdev->lock);
		return 0;
	}
	case QIV_CAMERA_IOC_STOP:
		mutex_lock(&cdev->lock);
		if (fh->started) {
			fh->started = false;
			if (cdev->active_streams > 0)
				--cdev->active_streams;
			if (cdev->active_streams == 0) {
				smp_store_release(&cdev->ctrl->stream_state, QIV_CAMERA_STATE_STOPPED);
				qiv_bus_ring_doorbell(cdev->qdev);
			}
		}
		mutex_unlock(&cdev->lock);
		return 0;
	case QIV_CAMERA_IOC_GET_INFO: {
		struct QivCameraFrameInfo info;
		bool consistent = false;
		int tries;

		memset(&info, 0, sizeof(info));
		for (tries = 0; tries < 8; ++tries) {
			u32 seq1 = smp_load_acquire(&cdev->ctrl->frame_seq);
			u32 seq2;

			if ((seq1 & 1u) != 0u) {
				cpu_relax();
				continue;
			}
			info.status_flags = READ_ONCE(cdev->ctrl->status_flags);
			info.active_slot = READ_ONCE(cdev->ctrl->active_slot);
			info.frame_seq = seq1;
			info.width = READ_ONCE(cdev->ctrl->frame_width);
			info.height = READ_ONCE(cdev->ctrl->frame_height);
			info.stride = READ_ONCE(cdev->ctrl->frame_stride);
			info.format = READ_ONCE(cdev->ctrl->frame_format);
			info.timestamp_ns = READ_ONCE(cdev->ctrl->frame_timestamp_ns);
			smp_rmb();
			seq2 = READ_ONCE(cdev->ctrl->frame_seq);
			if (seq1 == seq2 && (seq1 & 1u) == 0u) {
				consistent = true;
				break;
			}
			cpu_relax();
		}
		if (!consistent)
			return -EAGAIN;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations qiv_camera_fops = {
	.owner          = THIS_MODULE,
	.open           = qiv_camera_open,
	.release        = qiv_camera_release,
	.mmap           = qiv_camera_mmap,
	.unlocked_ioctl = qiv_camera_ioctl,
	.llseek         = noop_llseek,
};

static int qiv_camera_probe(struct qiv_device *qdev)
{
	struct qiv_camera_dev *cdev;
	int ret;

	cdev = kzalloc(sizeof(*cdev), GFP_KERNEL);
	if (!cdev)
		return -ENOMEM;

	cdev->qdev = qdev;
	mutex_init(&cdev->lock);
	atomic_set(&cdev->open_count, 0);
	cdev->active_streams = 0;

	if (qdev->ring_size < QIV_CAMERA_RING_TOTAL_SIZE || qdev->aux_size < QIV_CAMERA_AUX_SIZE) {
		ret = -EINVAL;
		goto err_free;
	}

	cdev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	cdev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!cdev->ring_mem || !cdev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (cdev->ctrl->magic != QIV_CAMERA_MAGIC ||
	    cdev->ctrl->version != QIV_CAMERA_VERSION ||
	    cdev->ctrl->num_slots != QIV_CAMERA_NUM_SLOTS ||
	    cdev->ctrl->slot_size != QIV_CAMERA_SLOT_SIZE) {
		ret = -EINVAL;
		goto err_unmap;
	}

	cdev->misc.minor = MISC_DYNAMIC_MINOR;
	cdev->misc.name = "qiv_camera";
	cdev->misc.fops = &qiv_camera_fops;
	cdev->misc.mode = 0660;

	g_qiv_camera = cdev;
	ret = misc_register(&cdev->misc);
	if (ret) {
		g_qiv_camera = NULL;
		goto err_unmap;
	}

	smp_store_release(&cdev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, cdev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_camera: ready (/dev/qiv_camera %ux%u NV12 x%u slots)\n",
		QIV_CAMERA_MAX_WIDTH, QIV_CAMERA_MAX_HEIGHT, QIV_CAMERA_NUM_SLOTS);
	return 0;

err_unmap:
	if (cdev->ctrl)
		memunmap(cdev->ctrl);
	if (cdev->ring_mem)
		memunmap(cdev->ring_mem);
err_free:
	kfree(cdev);
	return ret;
}

static void qiv_camera_remove(struct qiv_device *qdev)
{
	struct qiv_camera_dev *cdev = dev_get_drvdata(&qdev->dev);
	int wait_ms = 0;

	if (!cdev)
		return;
	g_qiv_camera = NULL;
	smp_store_release(&cdev->ctrl->stream_state, QIV_CAMERA_STATE_STOPPED);
	smp_store_release(&cdev->ctrl->guest_ready, 0u);
	qiv_bus_ring_doorbell(qdev);
	qiv_bus_set_device_ready(qdev, false);
	misc_deregister(&cdev->misc);
	while (atomic_read(&cdev->open_count) > 0 && wait_ms < 2000) {
		msleep(5);
		wait_ms += 5;
	}
	memunmap(cdev->ctrl);
	memunmap(cdev->ring_mem);
	kfree(cdev);
}

static struct qiv_driver qiv_camera_driver = {
	.driver = {
		.name = "qiv_camera",
	},
	.device_id = QIV_DEV_CAMERA,
	.probe     = qiv_camera_probe,
	.remove    = qiv_camera_remove,
};

static int __init qiv_camera_init(void)
{
	return qiv_register_driver(&qiv_camera_driver);
}
device_initcall(qiv_camera_init);
