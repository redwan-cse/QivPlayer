// SPDX-License-Identifier: GPL-2.0-only
#include "qiv_bus.h"

#include <linux/acpi.h>
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/hw_random.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/kernel.h>
#include <linux/memfd.h>
#include <linux/mman.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

static void __iomem *qiv_bus_mmio;
static void __iomem *qiv_doorbell_mmio;

static u32 qiv_mmio_read32(u64 offset)
{
	return readl(qiv_bus_mmio + offset);
}

static u64 qiv_mmio_read64(u64 offset)
{
	u64 lo = readl(qiv_bus_mmio + offset);
	u64 hi = readl(qiv_bus_mmio + offset + 4);

	return lo | (hi << 32);
}

static int qiv_bus_match(struct device *dev, struct device_driver *drv)
{
	struct qiv_device *qdev = to_qiv_device(dev);
	struct qiv_driver *qdrv = to_qiv_driver(drv);

	return qdev->device_id == qdrv->device_id;
}

static int qiv_bus_probe(struct device *dev)
{
	struct qiv_device *qdev = to_qiv_device(dev);
	struct qiv_driver *qdrv = to_qiv_driver(dev->driver);

	if (!qdrv->probe)
		return -ENODEV;
	return qdrv->probe(qdev);
}

static void qiv_bus_remove(struct device *dev)
{
	struct qiv_device *qdev = to_qiv_device(dev);
	struct qiv_driver *qdrv = to_qiv_driver(dev->driver);

	if (qdrv->remove)
		qdrv->remove(qdev);
}

static struct bus_type qiv_bus_type = {
	.name   = "qiv",
	.match  = qiv_bus_match,
	.probe  = qiv_bus_probe,
	.remove = qiv_bus_remove,
};

static void qiv_device_release(struct device *dev)
{
	struct qiv_device *qdev = to_qiv_device(dev);

	if (qdev->irq_acpi_registered)
		acpi_unregister_gsi(qdev->gsi);
	kfree(qdev);
}

int qiv_register_driver(struct qiv_driver *qdrv)
{
	qdrv->driver.bus = &qiv_bus_type;
	return driver_register(&qdrv->driver);
}

void qiv_unregister_driver(struct qiv_driver *qdrv)
{
	driver_unregister(&qdrv->driver);
}

void qiv_bus_ring_doorbell(const struct qiv_device *qdev)
{
	if (unlikely(!qiv_doorbell_mmio || !qdev))
		return;
	/* 32-bit register-source MMIO write hits WHPX zero-exit doorbell fast path. */
	writel(1u, qiv_doorbell_mmio + qdev->doorbell_offset);
}

void qiv_bus_set_device_ready(const struct qiv_device *qdev, bool ready)
{
	u64 off;
	u32 val;

	if (!qiv_bus_mmio || !qdev)
		return;
	off = sizeof(struct QivBusHeader) +
	      (u64)qdev->slot * sizeof(struct QivBusDeviceDesc) +
	      offsetof(struct QivBusDeviceDesc, flags);
	val = QIV_DEV_FLAG_PRESENT | (ready ? QIV_DEV_FLAG_READY : 0u);
	writel(val, qiv_bus_mmio + off);
}

int qiv_ring_attach(struct qiv_ring_view *ring, void *mem, size_t total_bytes)
{
	struct QivRingHeader *hdr;
	u32 cap, mask;
	size_t max_data;

	if (!ring || !mem || total_bytes <= sizeof(struct QivRingHeader))
		return -EINVAL;
	if (((uintptr_t)mem % QIV_CACHE_LINE_SIZE) != 0)
		return -EINVAL;

	hdr = (struct QivRingHeader *)mem;
	if (READ_ONCE(hdr->magic) != QIV_RING_MAGIC ||
	    READ_ONCE(hdr->version) != QIV_RING_VERSION)
		return -EINVAL;

	cap = READ_ONCE(hdr->capacity);
	mask = READ_ONCE(hdr->mask);
	max_data = total_bytes - sizeof(struct QivRingHeader);
	if (cap == 0 || (cap & (cap - 1u)) != 0 || mask != (cap - 1u) || cap > max_data)
		return -EINVAL;

	ring->hdr = hdr;
	ring->data = (u8 *)mem + sizeof(struct QivRingHeader);
	ring->capacity = cap;
	ring->mask = mask;
	return 0;
}

u32 qiv_ring_readable(const struct qiv_ring_view *ring)
{
	u32 r = smp_load_acquire(&ring->hdr->read_idx);
	u32 w = smp_load_acquire(&ring->hdr->write_idx);
	u32 used = w - r;

	return used <= ring->capacity ? used : 0u;
}

u32 qiv_ring_writable(const struct qiv_ring_view *ring)
{
	u32 r = smp_load_acquire(&ring->hdr->read_idx);
	u32 w = smp_load_acquire(&ring->hdr->write_idx);
	u32 used = w - r;

	return used <= ring->capacity ? (ring->capacity - used) : 0u;
}

bool qiv_ring_push(struct qiv_ring_view *ring, const void *src, size_t len, bool *should_ring)
{
	u32 w, r, used, free_bytes, count, offset, first;

	if (should_ring)
		*should_ring = false;
	if (len == 0)
		return true;
	if (len > ring->capacity)
		return false;

	w = READ_ONCE(ring->hdr->write_idx);
	r = smp_load_acquire(&ring->hdr->read_idx);
	used = w - r;
	if (used > ring->capacity)
		return false;
	free_bytes = ring->capacity - used;
	if (len > free_bytes)
		return false;

	count = (u32)len;
	offset = w & ring->mask;
	first = min(count, ring->capacity - offset);
	memcpy(ring->data + offset, src, first);
	if (first < count)
		memcpy(ring->data, (const u8 *)src + first, count - first);

	smp_store_release(&ring->hdr->write_idx, w + count);
	/* Full fence pairs with host consumer's seq_cst fence after setting host_sleeping = 1. */
	smp_mb();
	if (should_ring)
		*should_ring = (READ_ONCE(ring->hdr->host_sleeping) != 0u);
	return true;
}

size_t qiv_ring_pop(struct qiv_ring_view *ring, void *dst, size_t len)
{
	u32 r, w, avail, to_read, offset, first;

	if (len == 0)
		return 0;

	r = READ_ONCE(ring->hdr->read_idx);
	w = smp_load_acquire(&ring->hdr->write_idx);
	avail = w - r;
	if (avail == 0 || avail > ring->capacity)
		return 0;

	to_read = (u32)min_t(size_t, len, avail);
	offset = r & ring->mask;
	first = min(to_read, ring->capacity - offset);
	memcpy(dst, ring->data + offset, first);
	if (first < to_read)
		memcpy((u8 *)dst + first, ring->data, to_read - first);

	smp_store_release(&ring->hdr->read_idx, r + to_read);
	return to_read;
}

static int __init qiv_bus_init(void)
{
	u32 magic, version, num_devices, i;
	int ret;

	qiv_bus_mmio = ioremap(QIV_GPA_BUS_MMIO, PAGE_SIZE);
	if (!qiv_bus_mmio)
		return -ENOMEM;

	magic = qiv_mmio_read32(offsetof(struct QivBusHeader, magic));
	version = qiv_mmio_read32(offsetof(struct QivBusHeader, version));
	if (magic != QIV_BUS_MAGIC || version != QIV_BUS_VERSION) {
		iounmap(qiv_bus_mmio);
		qiv_bus_mmio = NULL;
		return 0;
	}

	qiv_doorbell_mmio = ioremap(QIV_GPA_DOORBELL_BASE, PAGE_SIZE);
	if (!qiv_doorbell_mmio) {
		iounmap(qiv_bus_mmio);
		qiv_bus_mmio = NULL;
		return -ENOMEM;
	}

	ret = bus_register(&qiv_bus_type);
	if (ret) {
		iounmap(qiv_doorbell_mmio);
		iounmap(qiv_bus_mmio);
		qiv_doorbell_mmio = NULL;
		qiv_bus_mmio = NULL;
		return ret;
	}

	num_devices = qiv_mmio_read32(offsetof(struct QivBusHeader, num_devices));
	if (num_devices > QIV_BUS_MAX_DEVICES)
		num_devices = QIV_BUS_MAX_DEVICES;

	pr_info("qiv_bus: discovered QivPlayer paravirt bus v%u (%u devices)\n",
		version, num_devices);

	for (i = 0; i < num_devices; ++i) {
		u64 base = sizeof(struct QivBusHeader) +
			   (u64)i * sizeof(struct QivBusDeviceDesc);
		u32 flags = qiv_mmio_read32(base + offsetof(struct QivBusDeviceDesc, flags));
		struct qiv_device *qdev;

		if (!(flags & QIV_DEV_FLAG_PRESENT))
			continue;

		qdev = kzalloc(sizeof(*qdev), GFP_KERNEL);
		if (!qdev)
			continue;

		qdev->slot = i;
		qdev->device_id = qiv_mmio_read32(base + offsetof(struct QivBusDeviceDesc, device_id));
		qdev->gsi = qiv_mmio_read32(base + offsetof(struct QivBusDeviceDesc, gsi));
		qdev->irq_vector = qiv_mmio_read32(base + offsetof(struct QivBusDeviceDesc, irq_vector));
		qdev->doorbell_offset = qiv_mmio_read32(base + offsetof(struct QivBusDeviceDesc, doorbell_offset));
		qdev->ring_gpa = qiv_mmio_read64(base + offsetof(struct QivBusDeviceDesc, ring_gpa));
		qdev->ring_size = qiv_mmio_read64(base + offsetof(struct QivBusDeviceDesc, ring_size));
		qdev->aux_gpa = qiv_mmio_read64(base + offsetof(struct QivBusDeviceDesc, aux_gpa));
		qdev->aux_size = qiv_mmio_read64(base + offsetof(struct QivBusDeviceDesc, aux_size));
		qdev->features = qiv_mmio_read64(base + offsetof(struct QivBusDeviceDesc, features));

		/* Register GSI with ACPI/IOAPIC so slots >= 9 (GSIs 16..22) get valid IRQ descriptors. */
		ret = acpi_register_gsi(&qdev->dev, qdev->gsi,
					ACPI_EDGE_SENSITIVE, ACPI_ACTIVE_HIGH);
		if (ret >= 0) {
			qdev->irq = ret;
			qdev->irq_acpi_registered = true;
		} else if (qdev->gsi < 16u) {
			qdev->irq = (int)qdev->gsi;
			qdev->irq_acpi_registered = false;
		} else {
			pr_err("qiv_bus: failed to register GSI %u for slot %u: %d\n",
			       qdev->gsi, i, ret);
			kfree(qdev);
			continue;
		}

		qdev->dev.bus = &qiv_bus_type;
		qdev->dev.release = qiv_device_release;
		dev_set_name(&qdev->dev, "qiv%u", i);

		ret = device_register(&qdev->dev);
		if (ret) {
			pr_err("qiv_bus: failed to register device slot %u: %d\n", i, ret);
			put_device(&qdev->dev);
		}
	}

	return 0;
}
subsys_initcall(qiv_bus_init);

#ifdef CONFIG_HW_RANDOM
static int qiv_hwrng_read(struct hwrng *rng, void *buf, size_t max, bool wait)
{
	unsigned long *dst = buf;
	size_t words = max / sizeof(unsigned long);
	size_t filled = 0;
	size_t filled_bytes;

	(void)rng;
	(void)wait;

	if (words > 0) {
		filled = arch_get_random_seed_longs(dst, words);
		if (filled < words)
			filled += arch_get_random_longs(dst + filled, words - filled);
	}
	filled_bytes = filled * sizeof(unsigned long);

	/* Fill any trailing <sizeof(unsigned long) bytes strictly from CPU hardware RNG. */
	if (filled == words && filled_bytes < max) {
		unsigned long tail = 0;

		if (arch_get_random_seed_longs(&tail, 1) == 1 ||
		    arch_get_random_longs(&tail, 1) == 1) {
			size_t rem = max - filled_bytes;

			memcpy((u8 *)buf + filled_bytes, &tail, rem);
			filled_bytes += rem;
		}
	}
	return (int)filled_bytes;
}

static struct hwrng qiv_hwrng = {
	.name = "qiv-hwrng",
	.read = qiv_hwrng_read,
	.quality = 1000,
};

static int __init qiv_hwrng_init(void)
{
	int ret = hwrng_register(&qiv_hwrng);

	if (ret)
		pr_warn("qiv_bus: hwrng_register failed: %d\n", ret);
	return 0;
}
late_initcall(qiv_hwrng_init);
#endif

/*
 * Android GKI 6.1 memfd-ashmem ioctl compatibility shim.
 * Wired to shmem_file_operations.unlocked_ioctl so Android 16 libcutils
 * (sys.use_memfd=true) and ApplicationSharedMemory work natively on memfd.
 */
struct qiv_ashmem_pin {
	u32 offset;
	u32 len;
};

#define QIV_ASHMEM_IOC           0x77
#define QIV_ASHMEM_NAME_LEN      256
#define QIV_ASHMEM_SET_NAME      _IOW(QIV_ASHMEM_IOC, 1, char[QIV_ASHMEM_NAME_LEN])
#define QIV_ASHMEM_GET_NAME      _IOR(QIV_ASHMEM_IOC, 2, char[QIV_ASHMEM_NAME_LEN])
#define QIV_ASHMEM_SET_SIZE      _IOW(QIV_ASHMEM_IOC, 3, size_t)
#define QIV_ASHMEM_GET_SIZE      _IO(QIV_ASHMEM_IOC, 4)
#define QIV_ASHMEM_SET_PROT_MASK _IOW(QIV_ASHMEM_IOC, 5, unsigned long)
#define QIV_ASHMEM_GET_PROT_MASK _IO(QIV_ASHMEM_IOC, 6)
#define QIV_ASHMEM_PIN           _IOW(QIV_ASHMEM_IOC, 7, struct qiv_ashmem_pin)
#define QIV_ASHMEM_UNPIN         _IOW(QIV_ASHMEM_IOC, 8, struct qiv_ashmem_pin)
#define QIV_ASHMEM_GET_PIN_STAT  _IO(QIV_ASHMEM_IOC, 9)
#define QIV_ASHMEM_PURGE_CACHES  _IO(QIV_ASHMEM_IOC, 10)
#define QIV_ASHMEM_GET_FILE_ID   _IOR(QIV_ASHMEM_IOC, 11, unsigned long)

long qiv_memfd_ashmem_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
long qiv_memfd_ashmem_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	const char *dname;
	long seals;

	if (!file || !file->f_path.dentry)
		return -ENOTTY;
	dname = file->f_path.dentry->d_name.name;
	if (!dname || strncmp(dname, "memfd:", 6) != 0)
		return -ENOTTY;

	switch (cmd) {
	case QIV_ASHMEM_GET_SIZE:
		return (long)i_size_read(file_inode(file));
	case QIV_ASHMEM_GET_NAME: {
		char kname[QIV_ASHMEM_NAME_LEN];

		strscpy_pad(kname, dname + 6, sizeof(kname));
		if (copy_to_user((void __user *)arg, kname, sizeof(kname)))
			return -EFAULT;
		return 0;
	}
	case QIV_ASHMEM_SET_NAME:
		return 0;
	case QIV_ASHMEM_SET_SIZE:
		return -EINVAL;
	case QIV_ASHMEM_GET_PROT_MASK:
		seals = memfd_fcntl(file, F_GET_SEALS, 0);
		if (seals < 0)
			return PROT_READ | PROT_WRITE;
		return (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
			? PROT_READ : (PROT_READ | PROT_WRITE);
	case QIV_ASHMEM_SET_PROT_MASK:
		if (arg & ~(unsigned long)(PROT_READ | PROT_WRITE | PROT_EXEC))
			return -EINVAL;
		if (arg & PROT_WRITE) {
			seals = memfd_fcntl(file, F_GET_SEALS, 0);
			if (seals >= 0 && (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)))
				return -EINVAL;
			return 0;
		}
		return memfd_fcntl(file, F_ADD_SEALS, F_SEAL_FUTURE_WRITE);
	case QIV_ASHMEM_PIN:
	case QIV_ASHMEM_UNPIN:
	case QIV_ASHMEM_PURGE_CACHES:
		return 0;
	case QIV_ASHMEM_GET_PIN_STAT:
		return 1; /* ASHMEM_IS_PINNED */
	case QIV_ASHMEM_GET_FILE_ID: {
		unsigned long ino = file_inode(file)->i_ino;
		if (copy_to_user((void __user *)arg, &ino, sizeof(ino)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}
}
