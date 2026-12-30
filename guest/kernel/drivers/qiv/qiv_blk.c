// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/atomic.h>
#include <linux/blk-mq.h>
#include <linux/blkdev.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <qiv/abi/qiv_blk_abi.h>

#define QIV_BLK_QUEUE_DEPTH  64u
#define QIV_BLK_MAX_SEGMENTS 64u

struct qiv_blk_pdu {
	atomic_t remaining;
	blk_status_t status;
};

struct qiv_blk_dev {
	struct qiv_device *qdev;
	int index;
	void *ring_mem;
	struct QivBlkConfig *cfg;
	struct qiv_ring_view req_ring;
	struct qiv_ring_view rsp_ring;
	spinlock_t req_lock;
	spinlock_t rsp_lock;
	atomic_t inflight_segs;
	u32 max_inflight_segs;
	struct blk_mq_tag_set tag_set;
	struct gendisk *disk;
	int major;
};

static atomic_t qiv_blk_index = ATOMIC_INIT(0);

static const struct block_device_operations qiv_blk_fops = {
	.owner = THIS_MODULE,
};

static blk_status_t qiv_blk_queue_rq(struct blk_mq_hw_ctx *hctx,
				     const struct blk_mq_queue_data *bd)
{
	struct qiv_blk_dev *bdev = hctx->queue->queuedata;
	struct request *rq = bd->rq;
	struct qiv_blk_pdu *pdu = blk_mq_rq_to_pdu(rq);
	enum req_op op = req_op(rq);
	unsigned long flags;
	u32 n_segs = 0;
	bool need_doorbell = false;
	struct req_iterator iter;
	struct bio_vec bvec;
	sector_t sector;

	if (op == REQ_OP_FLUSH) {
		n_segs = 1;
	} else if (op == REQ_OP_DISCARD) {
		if ((bdev->cfg->flags & QIV_BLK_FLAG_READONLY) ||
		    !(bdev->cfg->flags & QIV_BLK_FLAG_DISCARD))
			return BLK_STS_NOTSUPP;
		if (blk_rq_bytes(rq) == 0) {
			blk_mq_start_request(rq);
			blk_mq_end_request(rq, BLK_STS_OK);
			return BLK_STS_OK;
		}
		n_segs = 1;
	} else if (op == REQ_OP_READ || op == REQ_OP_WRITE) {
		rq_for_each_segment(bvec, rq, iter)
			++n_segs;
		if (n_segs == 0) {
			blk_mq_start_request(rq);
			blk_mq_end_request(rq, BLK_STS_OK);
			return BLK_STS_OK;
		}
	} else {
		return BLK_STS_NOTSUPP;
	}

	spin_lock_irqsave(&bdev->req_lock, flags);
	if ((u32)atomic_read(&bdev->inflight_segs) + n_segs > bdev->max_inflight_segs ||
	    qiv_ring_writable(&bdev->req_ring) < n_segs * sizeof(struct QivBlkRequest)) {
		spin_unlock_irqrestore(&bdev->req_lock, flags);
		return BLK_STS_RESOURCE;
	}

	atomic_add((int)n_segs, &bdev->inflight_segs);
	atomic_set(&pdu->remaining, (int)n_segs);
	pdu->status = BLK_STS_OK;
	blk_mq_start_request(rq);

	if (op == REQ_OP_FLUSH) {
		struct QivBlkRequest req;
		bool ring_db = false;

		memset(&req, 0, sizeof(req));
		req.req_id = (u64)rq->tag;
		req.op = QIV_BLK_OP_FLUSH;
		qiv_ring_push(&bdev->req_ring, &req, sizeof(req), &ring_db);
		if (ring_db)
			need_doorbell = true;
	} else if (op == REQ_OP_DISCARD) {
		struct QivBlkRequest req;
		bool ring_db = false;

		memset(&req, 0, sizeof(req));
		req.req_id = (u64)rq->tag;
		req.op = QIV_BLK_OP_DISCARD;
		req.sector = (u64)blk_rq_pos(rq);
		req.length = blk_rq_bytes(rq);
		qiv_ring_push(&bdev->req_ring, &req, sizeof(req), &ring_db);
		if (ring_db)
			need_doorbell = true;
	} else {
		sector = blk_rq_pos(rq);
		rq_for_each_segment(bvec, rq, iter) {
			struct QivBlkRequest req;
			bool ring_db = false;

			memset(&req, 0, sizeof(req));
			req.req_id = (u64)rq->tag;
			req.op = (op == REQ_OP_WRITE) ? QIV_BLK_OP_WRITE : QIV_BLK_OP_READ;
			req.sector = (u64)sector;
			req.guest_gpa = (u64)(page_to_phys(bvec.bv_page) + bvec.bv_offset);
			req.length = bvec.bv_len;

			qiv_ring_push(&bdev->req_ring, &req, sizeof(req), &ring_db);
			if (ring_db)
				need_doorbell = true;
			sector += bvec.bv_len >> SECTOR_SHIFT;
		}
	}
	spin_unlock_irqrestore(&bdev->req_lock, flags);

	if (need_doorbell)
		qiv_bus_ring_doorbell(bdev->qdev);

	return BLK_STS_OK;
}

static const struct blk_mq_ops qiv_blk_mq_ops = {
	.queue_rq = qiv_blk_queue_rq,
};

static irqreturn_t qiv_blk_irq(int irq, void *dev_id)
{
	struct qiv_blk_dev *bdev = dev_id;
	struct QivBlkCompletion cmp;
	unsigned long flags;
	bool completed_any = false;

	spin_lock_irqsave(&bdev->rsp_lock, flags);
	while (qiv_ring_pop(&bdev->rsp_ring, &cmp, sizeof(cmp)) == sizeof(cmp)) {
		struct request *rq;
		struct qiv_blk_pdu *pdu;

		completed_any = true;
		atomic_dec(&bdev->inflight_segs);
		if (cmp.req_id >= QIV_BLK_QUEUE_DEPTH)
			continue;

		rq = blk_mq_tag_to_rq(bdev->tag_set.tags[0], (unsigned int)cmp.req_id);
		if (!rq)
			continue;

		pdu = blk_mq_rq_to_pdu(rq);
		if (cmp.status != QIV_BLK_STATUS_OK) {
			pdu->status = (cmp.status == QIV_BLK_STATUS_RO) ?
				      BLK_STS_NOTSUPP : BLK_STS_IOERR;
		}
		if (atomic_dec_and_test(&pdu->remaining))
			blk_mq_end_request(rq, pdu->status);
	}
	spin_unlock_irqrestore(&bdev->rsp_lock, flags);

	if (completed_any)
		blk_mq_run_hw_queues(bdev->disk->queue, true);

	return completed_any ? IRQ_HANDLED : IRQ_NONE;
}

static int qiv_blk_probe(struct qiv_device *qdev)
{
	struct qiv_blk_dev *bdev;
	struct gendisk *disk;
	int ret;

	bdev = kzalloc(sizeof(*bdev), GFP_KERNEL);
	if (!bdev)
		return -ENOMEM;

	bdev->qdev = qdev;
	bdev->index = atomic_fetch_inc(&qiv_blk_index);
	spin_lock_init(&bdev->req_lock);
	spin_lock_init(&bdev->rsp_lock);

	bdev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	bdev->cfg = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!bdev->ring_mem || !bdev->cfg) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (bdev->cfg->magic != QIV_BLK_MAGIC || bdev->cfg->version != QIV_BLK_VERSION) {
		ret = -EINVAL;
		goto err_unmap;
	}

	if ((u64)bdev->cfg->req_ring_offset > qdev->ring_size ||
	    (u64)bdev->cfg->req_ring_size > qdev->ring_size - bdev->cfg->req_ring_offset ||
	    (u64)bdev->cfg->rsp_ring_offset > qdev->ring_size ||
	    (u64)bdev->cfg->rsp_ring_size > qdev->ring_size - bdev->cfg->rsp_ring_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&bdev->req_ring,
			      (u8 *)bdev->ring_mem + bdev->cfg->req_ring_offset,
			      bdev->cfg->req_ring_size);
	if (ret)
		goto err_unmap;

	ret = qiv_ring_attach(&bdev->rsp_ring,
			      (u8 *)bdev->ring_mem + bdev->cfg->rsp_ring_offset,
			      bdev->cfg->rsp_ring_size);
	if (ret)
		goto err_unmap;

	atomic_set(&bdev->inflight_segs, 0);
	/* Keep total in-flight segments strictly below rsp_ring capacity so completions never drop. */
	bdev->max_inflight_segs = min_t(u32,
					bdev->rsp_ring.capacity / sizeof(struct QivBlkCompletion) - 1u,
					256u);
	if (bdev->max_inflight_segs < QIV_BLK_MAX_SEGMENTS)
		bdev->max_inflight_segs = QIV_BLK_MAX_SEGMENTS;

	bdev->major = register_blkdev(0, "qiv_blk");
	if (bdev->major < 0) {
		ret = bdev->major;
		goto err_unmap;
	}

	bdev->tag_set.ops = &qiv_blk_mq_ops;
	bdev->tag_set.nr_hw_queues = 1;
	bdev->tag_set.queue_depth = QIV_BLK_QUEUE_DEPTH;
	bdev->tag_set.numa_node = NUMA_NO_NODE;
	bdev->tag_set.cmd_size = sizeof(struct qiv_blk_pdu);
	bdev->tag_set.flags = BLK_MQ_F_SHOULD_MERGE;
	bdev->tag_set.driver_data = bdev;

	ret = blk_mq_alloc_tag_set(&bdev->tag_set);
	if (ret)
		goto err_blkdev;

	disk = blk_mq_alloc_disk(&bdev->tag_set, bdev);
	if (IS_ERR(disk)) {
		ret = PTR_ERR(disk);
		goto err_tagset;
	}

	bdev->disk = disk;
	disk->major = bdev->major;
	disk->first_minor = 0;
	disk->minors = 16;
	disk->fops = &qiv_blk_fops;
	disk->private_data = bdev;
	snprintf(disk->disk_name, DISK_NAME_LEN, "qiv_blk%d", bdev->index);

	blk_queue_logical_block_size(disk->queue, bdev->cfg->sector_size);
	blk_queue_physical_block_size(disk->queue, bdev->cfg->sector_size);
	blk_queue_max_segments(disk->queue, QIV_BLK_MAX_SEGMENTS);
	blk_queue_max_segment_size(disk->queue, bdev->cfg->max_segment_bytes);
	blk_queue_max_hw_sectors(disk->queue, bdev->cfg->max_segment_bytes >> SECTOR_SHIFT);
	if (bdev->cfg->flags & QIV_BLK_FLAG_FLUSH)
		blk_queue_write_cache(disk->queue, true, false);
	if ((bdev->cfg->flags & QIV_BLK_FLAG_DISCARD) &&
	    !(bdev->cfg->flags & QIV_BLK_FLAG_READONLY)) {
		blk_queue_max_discard_sectors(disk->queue,
					      bdev->cfg->max_segment_bytes >> SECTOR_SHIFT);
		disk->queue->limits.discard_granularity = 4096u;
	}
	if (bdev->cfg->flags & QIV_BLK_FLAG_READONLY)
		set_disk_ro(disk, 1);

	set_capacity(disk, bdev->cfg->capacity_sectors);

	ret = request_irq(qdev->irq, qiv_blk_irq, 0, disk->disk_name, bdev);
	if (ret) {
		pr_err("qiv_blk: request_irq(%d, gsi=%u) failed: %d\n", qdev->irq, qdev->gsi, ret);
		goto err_disk;
	}

	ret = add_disk(disk);
	if (ret)
		goto err_irq;

	dev_set_drvdata(&qdev->dev, bdev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_blk: registered /dev/%s (%llu sectors, %s, irq=%d)\n",
		disk->disk_name,
		(unsigned long long)bdev->cfg->capacity_sectors,
		(bdev->cfg->flags & QIV_BLK_FLAG_READONLY) ? "ro" : "rw",
		qdev->irq);
	return 0;

err_irq:
	free_irq(qdev->irq, bdev);
err_disk:
	put_disk(disk);
err_tagset:
	blk_mq_free_tag_set(&bdev->tag_set);
err_blkdev:
	unregister_blkdev(bdev->major, "qiv_blk");
err_unmap:
	if (bdev->cfg)
		memunmap(bdev->cfg);
	if (bdev->ring_mem)
		memunmap(bdev->ring_mem);
	kfree(bdev);
	return ret;
}

static void qiv_blk_remove(struct qiv_device *qdev)
{
	struct qiv_blk_dev *bdev = dev_get_drvdata(&qdev->dev);

	if (!bdev)
		return;
	qiv_bus_set_device_ready(qdev, false);
	del_gendisk(bdev->disk);
	free_irq(qdev->irq, bdev);
	put_disk(bdev->disk);
	blk_mq_free_tag_set(&bdev->tag_set);
	unregister_blkdev(bdev->major, "qiv_blk");
	memunmap(bdev->cfg);
	memunmap(bdev->ring_mem);
	kfree(bdev);
}

static struct qiv_driver qiv_blk_driver = {
	.driver = {
		.name = "qiv_blk",
	},
	.device_id = QIV_DEV_BLK,
	.probe     = qiv_blk_probe,
	.remove    = qiv_blk_remove,
};

static int __init qiv_blk_init(void)
{
	return qiv_register_driver(&qiv_blk_driver);
}
device_initcall(qiv_blk_init);
