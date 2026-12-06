// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/workqueue.h>

#include <qiv/abi/qiv_balloon_abi.h>

struct qiv_balloon_dev {
	struct qiv_device *qdev;
	void *ring_mem;
	struct QivBalloonControlPage *ctrl;
	struct qiv_ring_view h2g_ring;
	struct qiv_ring_view g2h_ring;
	struct work_struct work;
	struct mutex lock;
	u64 ballooned_gpas[QIV_BALLOON_MAX_SLABS];
	u32 ballooned_count;
};

static bool qiv_balloon_range_is_movable(unsigned long start_pfn, unsigned long nr_pages)
{
	unsigned long pfn;
	unsigned long end_pfn = start_pfn + nr_pages;

	if (nr_pages == 0 || end_pfn < start_pfn)
		return false;

	for (pfn = start_pfn; pfn < end_pfn; ++pfn) {
		struct page *page;

		if (!pfn_valid(pfn))
			return false;
		page = pfn_to_page(pfn);
		if (zone_idx(page_zone(page)) != ZONE_MOVABLE)
			return false;
	}
	return true;
}

static void qiv_balloon_fill_stats(struct qiv_balloon_dev *bdev, struct QivBalloonRsp *rsp)
{
	struct sysinfo si;
	unsigned long avail_pages;
	unsigned long page_kb = PAGE_SIZE / 1024ul;

	memset(&si, 0, sizeof(si));
	si_meminfo(&si);
	si_swapinfo(&si);
	avail_pages = si_mem_available();
	rsp->guest_mem_total_kb = (u64)si.totalram * page_kb;
	rsp->guest_mem_free_kb = (u64)si.freeram * page_kb;
	rsp->guest_mem_avail_kb = (u64)avail_pages * page_kb;
	rsp->guest_zram_used_kb = (si.totalswap >= si.freeswap)
		? (u64)(si.totalswap - si.freeswap) * page_kb
		: 0ULL;
	rsp->ballooned_slabs = bdev->ballooned_count;
}

static void qiv_balloon_handle_req(struct qiv_balloon_dev *bdev, const struct QivBalloonReq *req)
{
	struct QivBalloonRsp rsp;
	bool should_ring = false;

	memset(&rsp, 0, sizeof(rsp));
	rsp.req_id = req->req_id;
	rsp.slab_index = req->slab_index;

	mutex_lock(&bdev->lock);

	switch (req->opcode) {
	case QIV_BALLOON_OP_QUERY_STATS:
		rsp.status = QIV_BALLOON_STATUS_OK;
		qiv_balloon_fill_stats(bdev, &rsp);
		break;

	case QIV_BALLOON_OP_DEFLATE_SLAB: {
		unsigned long start_pfn;
		unsigned long nr_pages;
		int rc;

		if (req->slab_index == 0u ||
		    req->slab_index >= QIV_BALLOON_MAX_SLABS ||
		    req->slab_size != QIV_SLAB_SIZE ||
		    req->slab_gpa == 0ULL ||
		    (req->slab_gpa & (QIV_SLAB_SIZE - 1ULL)) != 0ULL) {
			rsp.status = QIV_BALLOON_STATUS_INVAL;
			break;
		}
		if (bdev->ballooned_gpas[req->slab_index] != 0ULL) {
			rsp.status = QIV_BALLOON_STATUS_OK;
			qiv_balloon_fill_stats(bdev, &rsp);
			break;
		}

		start_pfn = (unsigned long)(req->slab_gpa >> PAGE_SHIFT);
		nr_pages = (unsigned long)(QIV_SLAB_SIZE >> PAGE_SHIFT);
		if (!qiv_balloon_range_is_movable(start_pfn, nr_pages)) {
			rsp.status = QIV_BALLOON_STATUS_BUSY;
			qiv_balloon_fill_stats(bdev, &rsp);
			break;
		}

		rc = alloc_contig_range(start_pfn, start_pfn + nr_pages,
					MIGRATE_MOVABLE,
					GFP_KERNEL | __GFP_RETRY_MAYFAIL);
		if (rc != 0) {
			rsp.status = QIV_BALLOON_STATUS_BUSY;
			qiv_balloon_fill_stats(bdev, &rsp);
			break;
		}

		bdev->ballooned_gpas[req->slab_index] = req->slab_gpa;
		bdev->ballooned_count++;
		rsp.status = QIV_BALLOON_STATUS_OK;
		qiv_balloon_fill_stats(bdev, &rsp);
		break;
	}

	case QIV_BALLOON_OP_INFLATE_SLAB: {
		u64 gpa;
		unsigned long start_pfn;
		unsigned long nr_pages;

		if (req->slab_index == 0u || req->slab_index >= QIV_BALLOON_MAX_SLABS) {
			rsp.status = QIV_BALLOON_STATUS_INVAL;
			break;
		}
		gpa = bdev->ballooned_gpas[req->slab_index];
		if (gpa == 0ULL) {
			rsp.status = QIV_BALLOON_STATUS_OK;
			qiv_balloon_fill_stats(bdev, &rsp);
			break;
		}

		start_pfn = (unsigned long)(gpa >> PAGE_SHIFT);
		nr_pages = (unsigned long)(QIV_SLAB_SIZE >> PAGE_SHIFT);
		free_contig_range(start_pfn, nr_pages);
		bdev->ballooned_gpas[req->slab_index] = 0ULL;
		if (bdev->ballooned_count > 0u)
			bdev->ballooned_count--;
		rsp.status = QIV_BALLOON_STATUS_OK;
		qiv_balloon_fill_stats(bdev, &rsp);
		break;
	}

	default:
		rsp.status = QIV_BALLOON_STATUS_INVAL;
		break;
	}

	mutex_unlock(&bdev->lock);

	(void)qiv_ring_push(&bdev->g2h_ring, &rsp, sizeof(rsp), &should_ring);
	/* Always ring doorbell on balloon responses (low-frequency control RPCs). */
	qiv_bus_ring_doorbell(bdev->qdev);
}

static void qiv_balloon_work_fn(struct work_struct *work)
{
	struct qiv_balloon_dev *bdev = container_of(work, struct qiv_balloon_dev, work);
	struct QivBalloonReq req;

	while (qiv_ring_pop(&bdev->h2g_ring, &req, sizeof(req)) == sizeof(req))
		qiv_balloon_handle_req(bdev, &req);
}

static irqreturn_t qiv_balloon_irq(int irq, void *dev_id)
{
	struct qiv_balloon_dev *bdev = dev_id;

	(void)xchg(&bdev->ctrl->host_irq_pending, 0u);
	schedule_work(&bdev->work);
	return IRQ_HANDLED;
}

static int qiv_balloon_probe(struct qiv_device *qdev)
{
	struct qiv_balloon_dev *bdev;
	int ret;

	bdev = kzalloc(sizeof(*bdev), GFP_KERNEL);
	if (!bdev)
		return -ENOMEM;

	bdev->qdev = qdev;
	mutex_init(&bdev->lock);
	INIT_WORK(&bdev->work, qiv_balloon_work_fn);

	bdev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	bdev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!bdev->ring_mem || !bdev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (bdev->ctrl->magic != QIV_BALLOON_MAGIC ||
	    bdev->ctrl->version != QIV_BALLOON_VERSION ||
	    bdev->ctrl->slab_size != QIV_SLAB_SIZE) {
		ret = -EINVAL;
		goto err_unmap;
	}

	if ((u64)bdev->ctrl->h2g_ring_offset > qdev->ring_size ||
	    (u64)bdev->ctrl->h2g_ring_size > qdev->ring_size - bdev->ctrl->h2g_ring_offset ||
	    (u64)bdev->ctrl->g2h_ring_offset > qdev->ring_size ||
	    (u64)bdev->ctrl->g2h_ring_size > qdev->ring_size - bdev->ctrl->g2h_ring_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&bdev->h2g_ring,
			      (u8 *)bdev->ring_mem + bdev->ctrl->h2g_ring_offset,
			      bdev->ctrl->h2g_ring_size);
	if (ret)
		goto err_unmap;

	ret = qiv_ring_attach(&bdev->g2h_ring,
			      (u8 *)bdev->ring_mem + bdev->ctrl->g2h_ring_offset,
			      bdev->ctrl->g2h_ring_size);
	if (ret)
		goto err_unmap;

	ret = request_irq(qdev->irq, qiv_balloon_irq, 0, "qiv_balloon", bdev);
	if (ret) {
		pr_err("qiv_balloon: request_irq(%d, gsi=%u) failed: %d\n",
		       qdev->irq, qdev->gsi, ret);
		goto err_unmap;
	}

	smp_store_release(&bdev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, bdev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_balloon: ready (64 MiB contig slab balloon, max_slabs=%u, irq=%d)\n",
		bdev->ctrl->max_slabs, qdev->irq);
	return 0;

err_unmap:
	if (bdev->ctrl)
		memunmap(bdev->ctrl);
	if (bdev->ring_mem)
		memunmap(bdev->ring_mem);
	kfree(bdev);
	return ret;
}

static void qiv_balloon_remove(struct qiv_device *qdev)
{
	struct qiv_balloon_dev *bdev = dev_get_drvdata(&qdev->dev);

	if (!bdev)
		return;
	smp_store_release(&bdev->ctrl->guest_ready, 0u);
	qiv_bus_set_device_ready(qdev, false);
	free_irq(qdev->irq, bdev);
	flush_work(&bdev->work);
	memunmap(bdev->ctrl);
	memunmap(bdev->ring_mem);
	kfree(bdev);
}

static struct qiv_driver qiv_balloon_driver = {
	.driver = {
		.name = "qiv_balloon",
	},
	.device_id = QIV_DEV_BALLOON,
	.probe     = qiv_balloon_probe,
	.remove    = qiv_balloon_remove,
};

static int __init qiv_balloon_init(void)
{
	return qiv_register_driver(&qiv_balloon_driver);
}
device_initcall(qiv_balloon_init);
