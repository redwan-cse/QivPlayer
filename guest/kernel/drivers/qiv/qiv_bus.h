/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DRIVERS_QIV_BUS_H
#define _DRIVERS_QIV_BUS_H

#include <linux/device.h>
#include <linux/io.h>
#include <linux/types.h>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

struct qiv_device {
	struct device dev;
	u32 slot;
	u32 device_id;
	u32 gsi;
	int irq;
	bool irq_acpi_registered;
	u32 irq_vector;
	u32 doorbell_offset;
	u64 ring_gpa;
	u64 ring_size;
	u64 aux_gpa;
	u64 aux_size;
	u64 features;
};

struct qiv_driver {
	struct device_driver driver;
	u32 device_id;
	int (*probe)(struct qiv_device *qdev);
	void (*remove)(struct qiv_device *qdev);
};

#define to_qiv_device(d) container_of((d), struct qiv_device, dev)
#define to_qiv_driver(d) container_of((d), struct qiv_driver, driver)

int qiv_register_driver(struct qiv_driver *qdrv);
void qiv_unregister_driver(struct qiv_driver *qdrv);
void qiv_bus_ring_doorbell(const struct qiv_device *qdev);
void qiv_bus_set_device_ready(const struct qiv_device *qdev, bool ready);

/* Kernel-side lock-free SPSC ring view matching qiv::abi::SpscRingView */
struct qiv_ring_view {
	struct QivRingHeader *hdr;
	u8 *data;
	u32 capacity;
	u32 mask;
};

int qiv_ring_attach(struct qiv_ring_view *ring, void *mem, size_t total_bytes);
u32 qiv_ring_readable(const struct qiv_ring_view *ring);
u32 qiv_ring_writable(const struct qiv_ring_view *ring);
bool qiv_ring_push(struct qiv_ring_view *ring, const void *src, size_t len, bool *should_ring);
size_t qiv_ring_pop(struct qiv_ring_view *ring, void *dst, size_t len);

#endif /* _DRIVERS_QIV_BUS_H */
