// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <qiv/abi/qiv_touch_abi.h>

struct qiv_touch_dev {
	struct qiv_device *qdev;
	void *ring_mem;
	struct QivTouchControlPage *ctrl;
	struct qiv_ring_view h2g_ring;
	struct input_dev *touch_input;
	struct input_dev *kbd_input;
	struct work_struct work;
	u64 events_processed;
};

static void qiv_touch_handle_event(struct qiv_touch_dev *tdev, const struct QivInputEvent *ev)
{
	switch (ev->kind) {
	case QIV_INPUT_KIND_TOUCH_FRAME: {
		u32 mask = ev->slot_mask & ((1u << QIV_TOUCH_MAX_SLOTS) - 1u);
		u32 slot;

		for (slot = 0u; slot < QIV_TOUCH_MAX_SLOTS; ++slot) {
			const struct QivTouchSlot *s;

			if ((mask & (1u << slot)) == 0u)
				continue;

			s = &ev->slots[slot];
			input_mt_slot(tdev->touch_input, (int)slot);
			if (s->tracking_id >= 0) {
				u16 x = min_t(u16, s->x, (u16)QIV_TOUCH_ABS_MAX);
				u16 y = min_t(u16, s->y, (u16)QIV_TOUCH_ABS_MAX);
				u16 p = min_t(u16, s->pressure, (u16)255u);
				u16 m = min_t(u16, s->touch_major, (u16)255u);

				input_mt_report_slot_state(tdev->touch_input, MT_TOOL_FINGER, true);
				input_report_abs(tdev->touch_input, ABS_MT_POSITION_X, (int)x);
				input_report_abs(tdev->touch_input, ABS_MT_POSITION_Y, (int)y);
				input_report_abs(tdev->touch_input, ABS_MT_PRESSURE, (int)p);
				input_report_abs(tdev->touch_input, ABS_MT_TOUCH_MAJOR, (int)m);
			} else {
				input_mt_report_slot_state(tdev->touch_input, MT_TOOL_FINGER, false);
			}
		}
		input_mt_sync_frame(tdev->touch_input);
		input_sync(tdev->touch_input);
		break;
	}

	case QIV_INPUT_KIND_KEY:
		if (ev->key_code > 0u && ev->key_code < KEY_MAX &&
		    ev->key_value >= 0 && ev->key_value <= 2) {
			input_report_key(tdev->kbd_input, ev->key_code, ev->key_value);
			input_sync(tdev->kbd_input);
		}
		break;

	case QIV_INPUT_KIND_SCROLL:
		if (ev->scroll_y != 0)
			input_report_rel(tdev->kbd_input, REL_WHEEL, ev->scroll_y);
		if (ev->scroll_x != 0)
			input_report_rel(tdev->kbd_input, REL_HWHEEL, ev->scroll_x);
		if (ev->scroll_x != 0 || ev->scroll_y != 0)
			input_sync(tdev->kbd_input);
		break;

	default:
		break;
	}

	tdev->events_processed++;
	smp_store_release(&tdev->ctrl->guest_events_processed, tdev->events_processed);
}

static void qiv_touch_work_fn(struct work_struct *work)
{
	struct qiv_touch_dev *tdev = container_of(work, struct qiv_touch_dev, work);
	struct QivInputEvent ev;

	for (;;) {
		while (qiv_ring_pop(&tdev->h2g_ring, &ev, sizeof(ev)) == sizeof(ev))
			qiv_touch_handle_event(tdev, &ev);

		/* Re-arm coalesced IRQ flag; re-drain if host pushed concurrently. */
		if (xchg(&tdev->ctrl->host_irq_pending, 0u) == 0u) {
			if (qiv_ring_pop(&tdev->h2g_ring, &ev, sizeof(ev)) == sizeof(ev)) {
				qiv_touch_handle_event(tdev, &ev);
				continue;
			}
			break;
		}
	}
}

static irqreturn_t qiv_touch_irq(int irq, void *dev_id)
{
	struct qiv_touch_dev *tdev = dev_id;

	schedule_work(&tdev->work);
	return IRQ_HANDLED;
}

static int qiv_touch_register_inputs(struct qiv_touch_dev *tdev)
{
	struct input_dev *touch;
	struct input_dev *kbd;
	unsigned int code;
	int ret;

	touch = input_allocate_device();
	if (!touch)
		return -ENOMEM;

	touch->name = "qiv_touch";
	touch->phys = "qiv_bus/touch0";
	touch->id.bustype = BUS_VIRTUAL;
	touch->id.vendor = 0x5149;
	touch->id.product = 0x0001;
	touch->id.version = QIV_TOUCH_VERSION;

	__set_bit(INPUT_PROP_DIRECT, touch->propbit);
	__set_bit(EV_ABS, touch->evbit);
	__set_bit(EV_KEY, touch->evbit);
	__set_bit(BTN_TOUCH, touch->keybit);

	input_set_abs_params(touch, ABS_MT_POSITION_X, 0, QIV_TOUCH_ABS_MAX, 0, 0);
	input_set_abs_params(touch, ABS_MT_POSITION_Y, 0, QIV_TOUCH_ABS_MAX, 0, 0);
	input_set_abs_params(touch, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(touch, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	ret = input_mt_init_slots(touch, QIV_TOUCH_MAX_SLOTS, INPUT_MT_DIRECT);
	if (ret) {
		input_free_device(touch);
		return ret;
	}

	ret = input_register_device(touch);
	if (ret) {
		input_free_device(touch);
		return ret;
	}

	kbd = input_allocate_device();
	if (!kbd) {
		input_unregister_device(touch);
		return -ENOMEM;
	}

	kbd->name = "qiv_kbd";
	kbd->phys = "qiv_bus/kbd0";
	kbd->id.bustype = BUS_VIRTUAL;
	kbd->id.vendor = 0x5149;
	kbd->id.product = 0x0002;
	kbd->id.version = QIV_TOUCH_VERSION;

	__set_bit(EV_KEY, kbd->evbit);
	for (code = 1u; code < 256u; ++code)
		__set_bit(code, kbd->keybit);
	__set_bit(KEY_APPSELECT, kbd->keybit);
	__set_bit(EV_REL, kbd->evbit);
	__set_bit(REL_WHEEL, kbd->relbit);
	__set_bit(REL_HWHEEL, kbd->relbit);

	ret = input_register_device(kbd);
	if (ret) {
		input_free_device(kbd);
		input_unregister_device(touch);
		return ret;
	}

	tdev->touch_input = touch;
	tdev->kbd_input = kbd;
	return 0;
}

static int qiv_touch_probe(struct qiv_device *qdev)
{
	struct qiv_touch_dev *tdev;
	int ret;

	tdev = kzalloc(sizeof(*tdev), GFP_KERNEL);
	if (!tdev)
		return -ENOMEM;

	tdev->qdev = qdev;
	INIT_WORK(&tdev->work, qiv_touch_work_fn);

	tdev->ring_mem = memremap(qdev->ring_gpa, qdev->ring_size, MEMREMAP_WB);
	tdev->ctrl = memremap(qdev->aux_gpa, qdev->aux_size, MEMREMAP_WB);
	if (!tdev->ring_mem || !tdev->ctrl) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	if (tdev->ctrl->magic != QIV_TOUCH_MAGIC ||
	    tdev->ctrl->version != QIV_TOUCH_VERSION ||
	    tdev->ctrl->max_slots != QIV_TOUCH_MAX_SLOTS ||
	    tdev->ctrl->abs_max != QIV_TOUCH_ABS_MAX) {
		ret = -EINVAL;
		goto err_unmap;
	}

	if ((u64)tdev->ctrl->h2g_ring_offset > qdev->ring_size ||
	    (u64)tdev->ctrl->h2g_ring_size > qdev->ring_size - tdev->ctrl->h2g_ring_offset) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ret = qiv_ring_attach(&tdev->h2g_ring,
			      (u8 *)tdev->ring_mem + tdev->ctrl->h2g_ring_offset,
			      tdev->ctrl->h2g_ring_size);
	if (ret)
		goto err_unmap;

	ret = qiv_touch_register_inputs(tdev);
	if (ret)
		goto err_unmap;

	ret = request_irq(qdev->irq, qiv_touch_irq, 0, "qiv_touch", tdev);
	if (ret) {
		pr_err("qiv_touch: request_irq(%d, gsi=%u) failed: %d\n",
		       qdev->irq, qdev->gsi, ret);
		goto err_unreg;
	}

	smp_store_release(&tdev->ctrl->guest_ready, 1u);
	dev_set_drvdata(&qdev->dev, tdev);
	qiv_bus_set_device_ready(qdev, true);
	pr_info("qiv_touch: ready (10-slot MT direct + qiv_kbd, irq=%d)\n", qdev->irq);

	/* Drain any events pushed before probe completed. */
	schedule_work(&tdev->work);
	return 0;

err_unreg:
	input_unregister_device(tdev->kbd_input);
	input_unregister_device(tdev->touch_input);
err_unmap:
	if (tdev->ctrl)
		memunmap(tdev->ctrl);
	if (tdev->ring_mem)
		memunmap(tdev->ring_mem);
	kfree(tdev);
	return ret;
}

static void qiv_touch_remove(struct qiv_device *qdev)
{
	struct qiv_touch_dev *tdev = dev_get_drvdata(&qdev->dev);

	if (!tdev)
		return;
	smp_store_release(&tdev->ctrl->guest_ready, 0u);
	qiv_bus_set_device_ready(qdev, false);
	free_irq(qdev->irq, tdev);
	flush_work(&tdev->work);
	input_unregister_device(tdev->kbd_input);
	input_unregister_device(tdev->touch_input);
	memunmap(tdev->ctrl);
	memunmap(tdev->ring_mem);
	kfree(tdev);
}

static struct qiv_driver qiv_touch_driver = {
	.driver = {
		.name = "qiv_touch",
	},
	.device_id = QIV_DEV_TOUCH,
	.probe     = qiv_touch_probe,
	.remove    = qiv_touch_remove,
};

static int __init qiv_touch_init(void)
{
	return qiv_register_driver(&qiv_touch_driver);
}
device_initcall(qiv_touch_init);
