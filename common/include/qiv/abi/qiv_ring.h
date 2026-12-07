/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only */
#ifndef QIV_ABI_QIV_RING_H
#define QIV_ABI_QIV_RING_H

#ifdef __KERNEL__
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define QIV_RING_MAGIC      0x51495652u /* "QIVR" */
#define QIV_RING_VERSION    1u
#define QIV_CACHE_LINE_SIZE 64u

#ifdef __cplusplus
#define QIV_ALIGNAS(n) alignas(n)
#else
#define QIV_ALIGNAS(n) _Alignas(n)
#endif

/*
 * Lock-free Single-Producer Single-Consumer (SPSC) ring control header.
 *
 * Layout is 192 bytes across three 64-byte cache-line-aligned blocks to
 * prevent false sharing between immutable configuration, producer write_idx,
 * and consumer read_idx + host_sleeping doorbell coalescing flag.
 *
 * Ring payload bytes immediately follow this header at offset 192.
 * Capacity MUST be a non-zero power of two; indices advance monotonically
 * modulo 2^32 so (write_idx - read_idx) <= capacity across UINT32_MAX wrap.
 */
struct QivRingHeader {
    /* Cache line 0 (bytes 0..63): immutable configuration */
    QIV_ALIGNAS(64) uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t mask;
    uint8_t _pad0[48];

    /* Cache line 1 (bytes 64..127): producer-owned */
    QIV_ALIGNAS(64) uint32_t write_idx;
    uint8_t _pad1[60];

    /* Cache line 2 (bytes 128..191): consumer-owned */
    QIV_ALIGNAS(64) uint32_t read_idx;
    uint32_t host_sleeping;
    uint8_t _pad2[56];
};

#ifdef __cplusplus
static_assert(sizeof(QivRingHeader) == 192, "QivRingHeader must be 192 bytes");
static_assert(alignof(QivRingHeader) == 64, "QivRingHeader must be 64-byte aligned");
static_assert(offsetof(QivRingHeader, write_idx) == 64, "write_idx must lie on cache line 1");
static_assert(offsetof(QivRingHeader, read_idx) == 128, "read_idx must lie on cache line 2");
static_assert(offsetof(QivRingHeader, host_sleeping) == 132, "host_sleeping must follow read_idx");
#else
_Static_assert(sizeof(struct QivRingHeader) == 192, "QivRingHeader must be 192 bytes");
_Static_assert(_Alignof(struct QivRingHeader) == 64, "QivRingHeader must be 64-byte aligned");
_Static_assert(offsetof(struct QivRingHeader, write_idx) == 64, "write_idx must lie on cache line 1");
_Static_assert(offsetof(struct QivRingHeader, read_idx) == 128, "read_idx must lie on cache line 2");
_Static_assert(offsetof(struct QivRingHeader, host_sleeping) == 132, "host_sleeping must follow read_idx");
#endif

#ifdef __cplusplus

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string>

namespace qiv::abi {

class SpscRingView {
public:
    static constexpr bool is_power_of_two(uint32_t value) noexcept {
        return value != 0u && (value & (value - 1u)) == 0u;
    }

    static bool init(void* mem, size_t total_bytes) noexcept {
        if (mem == nullptr || total_bytes <= sizeof(QivRingHeader)) {
            return false;
        }
        if ((reinterpret_cast<uintptr_t>(mem) % QIV_CACHE_LINE_SIZE) != 0u) {
            return false;
        }
        const size_t data_bytes = total_bytes - sizeof(QivRingHeader);
        if (data_bytes > UINT32_MAX || !is_power_of_two(static_cast<uint32_t>(data_bytes))) {
            return false;
        }

        auto* hdr = static_cast<QivRingHeader*>(mem);
        std::memset(hdr, 0, sizeof(QivRingHeader));
        hdr->magic = QIV_RING_MAGIC;
        hdr->version = QIV_RING_VERSION;
        hdr->capacity = static_cast<uint32_t>(data_bytes);
        hdr->mask = hdr->capacity - 1u;
        return true;
    }

    static std::expected<SpscRingView, std::string> attach(void* mem, size_t total_bytes) noexcept {
        if (mem == nullptr || total_bytes <= sizeof(QivRingHeader)) {
            return std::unexpected("SpscRingView::attach: null buffer or smaller than header");
        }
        if ((reinterpret_cast<uintptr_t>(mem) % QIV_CACHE_LINE_SIZE) != 0u) {
            return std::unexpected("SpscRingView::attach: buffer not 64-byte cache-line aligned");
        }

        auto* hdr = static_cast<QivRingHeader*>(mem);
        if (hdr->magic != QIV_RING_MAGIC) {
            return std::unexpected("SpscRingView::attach: invalid ring magic");
        }
        if (hdr->version != QIV_RING_VERSION) {
            return std::unexpected("SpscRingView::attach: unsupported ring version");
        }
        const uint32_t cap = hdr->capacity;
        const uint32_t mask = hdr->mask;
        const size_t max_data_bytes = total_bytes - sizeof(QivRingHeader);
        if (!is_power_of_two(cap) || mask != (cap - 1u) || cap > max_data_bytes) {
            return std::unexpected("SpscRingView::attach: invalid ring capacity or mask");
        }

        auto* payload = static_cast<std::byte*>(mem) + sizeof(QivRingHeader);
        // Cache validated capacity/mask locally so guest shmem mutations cannot cause OOB access.
        return SpscRingView(hdr, payload, cap, mask);
    }

    bool push(std::span<const std::byte> data, bool& should_ring_doorbell) noexcept {
        should_ring_doorbell = false;
        if (data.empty()) {
            return true;
        }

        if (data.size() > capacity_) {
            return false;
        }

        const uint32_t w = std::atomic_ref<uint32_t>(hdr_->write_idx).load(std::memory_order_relaxed);
        const uint32_t r = std::atomic_ref<uint32_t>(hdr_->read_idx).load(std::memory_order_acquire);
        const uint32_t used = w - r;
        if (used > capacity_) {
            return false;
        }
        const uint32_t free_bytes = capacity_ - used;
        if (data.size() > free_bytes) {
            return false;
        }

        const uint32_t count = static_cast<uint32_t>(data.size());
        const uint32_t offset = w & mask_;
        const uint32_t first = std::min<uint32_t>(count, capacity_ - offset);
        std::memcpy(data_ + offset, data.data(), first);
        if (first < count) {
            std::memcpy(data_, data.data() + first, count - first);
        }

        std::atomic_ref<uint32_t>(hdr_->write_idx).store(w + count, std::memory_order_release);
        // Full fence pairs with consumer's seq_cst fence after setting host_sleeping = 1.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        should_ring_doorbell =
            (std::atomic_ref<uint32_t>(hdr_->host_sleeping).load(std::memory_order_relaxed) != 0u);
        return true;
    }

    size_t pop(std::span<std::byte> out) noexcept {
        if (out.empty()) {
            return 0u;
        }

        const uint32_t r = std::atomic_ref<uint32_t>(hdr_->read_idx).load(std::memory_order_relaxed);
        const uint32_t w = std::atomic_ref<uint32_t>(hdr_->write_idx).load(std::memory_order_acquire);
        const uint32_t avail = w - r;
        if (avail == 0u || avail > capacity_) {
            return 0u;
        }

        const uint32_t to_read = static_cast<uint32_t>(std::min<size_t>(out.size(), avail));
        const uint32_t offset = r & mask_;
        const uint32_t first = std::min<uint32_t>(to_read, capacity_ - offset);
        std::memcpy(out.data(), data_ + offset, first);
        if (first < to_read) {
            std::memcpy(out.data() + first, data_, to_read - first);
        }

        std::atomic_ref<uint32_t>(hdr_->read_idx).store(r + to_read, std::memory_order_release);
        return to_read;
    }

    size_t peek(std::span<std::byte> out) const noexcept {
        if (out.empty()) {
            return 0u;
        }
        const uint32_t r = std::atomic_ref<uint32_t>(hdr_->read_idx).load(std::memory_order_relaxed);
        const uint32_t w = std::atomic_ref<uint32_t>(hdr_->write_idx).load(std::memory_order_acquire);
        const uint32_t avail = w - r;
        if (avail == 0u || avail > capacity_) {
            return 0u;
        }
        const uint32_t to_read = static_cast<uint32_t>(std::min<size_t>(out.size(), avail));
        const uint32_t offset = r & mask_;
        const uint32_t first = std::min<uint32_t>(to_read, capacity_ - offset);
        std::memcpy(out.data(), data_ + offset, first);
        if (first < to_read) {
            std::memcpy(out.data() + first, data_, to_read - first);
        }
        return to_read;
    }

    void discard_all() noexcept {
        const uint32_t w = std::atomic_ref<uint32_t>(hdr_->write_idx).load(std::memory_order_acquire);
        std::atomic_ref<uint32_t>(hdr_->read_idx).store(w, std::memory_order_release);
    }

    void set_host_sleeping(bool sleeping) noexcept {
        std::atomic_ref<uint32_t>(hdr_->host_sleeping)
            .store(sleeping ? 1u : 0u, std::memory_order_release);
        if (sleeping) {
            // Ensure host_sleeping=1 is globally visible before consumer re-checks readable_bytes().
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
    }

    [[nodiscard]] bool host_sleeping() const noexcept {
        return std::atomic_ref<uint32_t>(hdr_->host_sleeping).load(std::memory_order_acquire) != 0u;
    }

    [[nodiscard]] uint32_t readable_bytes() const noexcept {
        const uint32_t r = std::atomic_ref<uint32_t>(hdr_->read_idx).load(std::memory_order_acquire);
        const uint32_t w = std::atomic_ref<uint32_t>(hdr_->write_idx).load(std::memory_order_acquire);
        const uint32_t used = w - r;
        return used <= capacity_ ? used : 0u;
    }

    [[nodiscard]] uint32_t writable_bytes() const noexcept {
        const uint32_t r = std::atomic_ref<uint32_t>(hdr_->read_idx).load(std::memory_order_acquire);
        const uint32_t w = std::atomic_ref<uint32_t>(hdr_->write_idx).load(std::memory_order_acquire);
        const uint32_t used = w - r;
        return used <= capacity_ ? (capacity_ - used) : 0u;
    }

    [[nodiscard]] QivRingHeader* header() const noexcept { return hdr_; }

private:
    SpscRingView(QivRingHeader* hdr, std::byte* data, uint32_t capacity, uint32_t mask) noexcept
        : hdr_(hdr), data_(data), capacity_(capacity), mask_(mask) {}

    QivRingHeader* hdr_ = nullptr;
    std::byte* data_ = nullptr;
    uint32_t capacity_ = 0;
    uint32_t mask_ = 0;
};

} // namespace qiv::abi

#endif /* __cplusplus */

#endif /* QIV_ABI_QIV_RING_H */
