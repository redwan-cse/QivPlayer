#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

#include <stddef.h>

_Static_assert(sizeof(struct QivRingHeader) == 192, "QivRingHeader must be 192 bytes in C11");
_Static_assert(offsetof(struct QivRingHeader, write_idx) == 64, "write_idx must be at offset 64");
_Static_assert(offsetof(struct QivRingHeader, read_idx) == 128, "read_idx must be at offset 128");
_Static_assert(offsetof(struct QivRingHeader, host_sleeping) == 132, "host_sleeping must be at offset 132");
_Static_assert(QIV_RING_MAGIC == 0x51495652u, "QIV_RING_MAGIC mismatch");
_Static_assert(QIV_BUS_MAGIC == 0x51495642u, "QIV_BUS_MAGIC mismatch");

int qiv_abi_c11_compat_check(void) {
    return (int)QIV_DEV_NET;
}
