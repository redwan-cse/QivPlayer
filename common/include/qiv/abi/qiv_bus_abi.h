/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_BUS_ABI_H
#define QIV_ABI_QIV_BUS_ABI_H

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

/* =========================================================================
 * Fixed Guest Physical Address (GPA) Map (Architecture Spec Section 5.2)
 * ========================================================================= */
#define QIV_SLAB_SIZE         (64ULL * 1024ULL * 1024ULL)

#define QIV_GPA_GDT           0x00001000ULL
#define QIV_GPA_TSS           0x00001100ULL
#define QIV_GPA_BOOT_PARAMS   0x00007000ULL
#define QIV_GPA_CMDLINE       0x00008000ULL
#define QIV_GPA_PAGE_TABLES   0x00009000ULL /* 6 pages: 0x9000..0xEFFF */
#define QIV_GPA_ACPI_RSDP     0x000E0000ULL /* 64 KiB:  0xE0000..0xEFFFF */
#define QIV_GPA_KERNEL_PREF   0x01000000ULL /* 16 MiB relocatable payload base */
#define QIV_GPA_INITRAMFS     0x04000000ULL /* 64 MiB (Slab 1) */

#define QIV_GPA_LOW_RAM_LIMIT 0xC0000000ULL /* 3.0 GiB (48 x 64 MiB slabs) */
#define QIV_GPA_ASG_BASE      0xC0000000ULL /* 512 MiB graphics shmem aperture */
#define QIV_GPA_ASG_SIZE      0x20000000ULL

#define QIV_GPA_BUS_MMIO      0xFE000000ULL /* 4 KiB discovery config page */
#define QIV_GPA_DOORBELL_BASE 0xFE001000ULL /* 4 KiB WHvNotificationPort doorbells */
#define QIV_GPA_RINGS_BASE    0xFE010000ULL /* Non-graphics paravirt SPSC rings */

#define QIV_GPA_IOAPIC        0xFEC00000ULL /* Minimal 24-pin virtual IOAPIC */
#define QIV_GPA_LAPIC         0xFEE00000ULL /* Hypervisor-owned Local APIC */
#define QIV_GPA_HIGH_RAM_BASE 0x100000000ULL /* 4.0 GiB+ high expansion slabs */

/* =========================================================================
 * PCI-less qiv_bus Discovery Page & Interrupt / Doorbell Assignments
 * ========================================================================= */
#define QIV_BUS_MAGIC         0x51495642u /* "QIVB" */
#define QIV_BUS_VERSION       1u
#define QIV_BUS_MAX_DEVICES   16u

#define QIV_DOORBELL_STRIDE   4u
#define QIV_IRQ_VECTOR_BASE   0x40u /* Direct x2APIC vectors 0x40..0x4F */
#define QIV_GSI_BASE          8u    /* Virtual IOAPIC GSIs 8..23 */

#define QIV_DOORBELL_GPA(slot) \
    (QIV_GPA_DOORBELL_BASE + ((uint64_t)(slot) * (uint64_t)QIV_DOORBELL_STRIDE))

enum QivDeviceId {
    QIV_DEV_BLK     = 0,
    QIV_DEV_ADB     = 1,
    QIV_DEV_TOUCH   = 2,
    QIV_DEV_AUDIO   = 3,
    QIV_DEV_ASG     = 4,
    QIV_DEV_BALLOON = 5,
    QIV_DEV_NET     = 6,
    QIV_DEV_CAMERA  = 7,
    QIV_DEV_GNSS    = 8,
    QIV_DEV_VIDEO   = 9
};

#define QIV_DEV_FLAG_PRESENT (1u << 0)
#define QIV_DEV_FLAG_READY   (1u << 1)

/* 64-byte fixed device descriptor in qiv_bus discovery page (offset 64 + i*64) */
struct QivBusDeviceDesc {
    uint32_t device_id;
    uint32_t flags;
    uint32_t gsi;
    uint32_t irq_vector;
    uint32_t doorbell_offset; /* Byte offset from QIV_GPA_DOORBELL_BASE */
    uint32_t reserved0;
    uint64_t ring_gpa;
    uint64_t ring_size;
    uint64_t aux_gpa;
    uint64_t aux_size;
    uint64_t features;
};

/* 64-byte fixed discovery header at QIV_GPA_BUS_MMIO (0xFE000000) */
struct QivBusHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t num_devices;
    uint32_t flags;
    uint64_t host_features;
    uint64_t guest_features;
    uint64_t reserved[4];
};

#ifdef __cplusplus
static_assert(sizeof(QivBusHeader) == 64, "QivBusHeader must be 64 bytes");
static_assert(sizeof(QivBusDeviceDesc) == 64, "QivBusDeviceDesc must be 64 bytes");
#else
_Static_assert(sizeof(struct QivBusHeader) == 64, "QivBusHeader must be 64 bytes");
_Static_assert(sizeof(struct QivBusDeviceDesc) == 64, "QivBusDeviceDesc must be 64 bytes");
#endif

#endif /* QIV_ABI_QIV_BUS_ABI_H */
