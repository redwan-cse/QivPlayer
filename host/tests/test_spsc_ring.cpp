#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_blk_abi.h>
#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_ring.h>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <thread>
#include <vector>

extern "C" int qiv_abi_c11_compat_check(void);

TEST_CASE("QivRingHeader and QivBus ABI layout matches specification", "[abi]") {
    static_assert(sizeof(QivRingHeader) == 192);
    static_assert(offsetof(QivRingHeader, write_idx) == 64);
    static_assert(offsetof(QivRingHeader, read_idx) == 128);
    static_assert(offsetof(QivRingHeader, host_sleeping) == 132);
    static_assert(QIV_RING_MAGIC == 0x51495652u);
    static_assert(QIV_RING_VERSION == 1u);

    static_assert(QIV_GPA_GDT == 0x00001000ULL);
    static_assert(QIV_GPA_BOOT_PARAMS == 0x00007000ULL);
    static_assert(QIV_GPA_CMDLINE == 0x00008000ULL);
    static_assert(QIV_GPA_PAGE_TABLES == 0x00009000ULL);
    static_assert(QIV_GPA_ACPI_RSDP == 0x000E0000ULL);
    static_assert(QIV_GPA_KERNEL_PREF == 0x01000000ULL);
    static_assert(QIV_GPA_INITRAMFS == 0x04000000ULL);
    static_assert(QIV_GPA_ASG_BASE == 0xC0000000ULL);
    static_assert(QIV_GPA_BUS_MMIO == 0xFE000000ULL);
    static_assert(QIV_GPA_DOORBELL_BASE == 0xFE001000ULL);
    static_assert(QIV_GPA_RINGS_BASE == 0xFE010000ULL);
    static_assert(QIV_GPA_IOAPIC == 0xFEC00000ULL);
    static_assert(QIV_GPA_LAPIC == 0xFEE00000ULL);
    static_assert(QIV_SLAB_SIZE == 64ULL * 1024ULL * 1024ULL);
    static_assert(QIV_BUS_MAGIC == 0x51495642u);
    static_assert(sizeof(QivBlkConfig) == 64);
    static_assert(sizeof(QivBlkRequest) == 64);
    static_assert(sizeof(QivBlkCompletion) == 32);
    static_assert(sizeof(QivAdbControlPage) == 64);
    static_assert(sizeof(QivAdbMessageHeader) == 24);
    static_assert(QIV_BLK_SECTOR_SIZE == 512u);
    static_assert(QIV_ADB_PROTOCOL_VERSION == 0x01000001u);
    static_assert(QIV_ADB_MAX_PAYLOAD == (1024u * 1024u));
    static_assert(QIV_ADB_RING_CAPACITY == (1024u * 1024u));

    REQUIRE(qiv_abi_c11_compat_check() == QIV_DEV_NET);
}

TEST_CASE("SpscRingView::init rejects invalid sizes, non-power-of-two capacities, and <64B alignment", "[abi][spsc]") {
    alignas(64) std::array<std::byte, 4096> buf{};

    REQUIRE_FALSE(qiv::abi::SpscRingView::init(nullptr, 4096));
    REQUIRE_FALSE(qiv::abi::SpscRingView::init(buf.data(), sizeof(QivRingHeader)));
    REQUIRE_FALSE(qiv::abi::SpscRingView::init(buf.data(), sizeof(QivRingHeader) + 100));
    REQUIRE_FALSE(qiv::abi::SpscRingView::init(buf.data(), sizeof(QivRingHeader) + 300));
    // Misaligned to 4 bytes (not 64-byte cache-line aligned) must be rejected.
    REQUIRE_FALSE(qiv::abi::SpscRingView::init(buf.data() + 4, sizeof(QivRingHeader) + 256));
    REQUIRE_FALSE(qiv::abi::SpscRingView::attach(buf.data() + 4, sizeof(QivRingHeader) + 256).has_value());

    REQUIRE(qiv::abi::SpscRingView::init(buf.data(), sizeof(QivRingHeader) + 256));
    auto view = qiv::abi::SpscRingView::attach(buf.data(), sizeof(QivRingHeader) + 256);
    REQUIRE(view.has_value());
    REQUIRE(view->readable_bytes() == 0);
    REQUIRE(view->writable_bytes() == 256);
}

TEST_CASE("SpscRingView ignores post-attach shared-memory capacity/mask tampering (TOCTOU safety)", "[abi][spsc]") {
    constexpr size_t kCap = 64;
    alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
    REQUIRE(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
    auto ring = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());

    // Simulate a buggy or malicious guest mutating immutable header fields after attach().
    ring.header()->capacity = 1024u * 1024u;
    ring.header()->mask = 0xFFFFFFFFu;

    REQUIRE(ring.writable_bytes() == kCap);
    REQUIRE(ring.readable_bytes() == 0);

    std::array<std::byte, 128> oversized{};
    bool db = false;
    REQUIRE_FALSE(ring.push(oversized, db));

    std::array<std::byte, 32> msg{};
    msg.fill(std::byte{0x5A});
    REQUIRE(ring.push(msg, db));
    REQUIRE(ring.readable_bytes() == 32);
    REQUIRE(ring.writable_bytes() == kCap - 32);

    std::array<std::byte, 32> out{};
    REQUIRE(ring.pop(out) == 32);
    REQUIRE(out == msg);
}

TEST_CASE("SpscRingView handles UINT32_MAX index wrap-around and ring boundary splits", "[abi][spsc]") {
    constexpr size_t kCap = 64;
    alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
    REQUIRE(qiv::abi::SpscRingView::init(mem.data(), mem.size()));

    auto view_res = qiv::abi::SpscRingView::attach(mem.data(), mem.size());
    REQUIRE(view_res.has_value());
    auto ring = *view_res;

    // Seed indices near UINT32_MAX to force unsigned modulo-2^32 wrap-around and buffer wrap.
    ring.header()->write_idx = 0xFFFFFFF0u;
    ring.header()->read_idx = 0xFFFFFFF0u;

    REQUIRE(ring.readable_bytes() == 0);
    REQUIRE(ring.writable_bytes() == kCap);

    std::array<std::byte, 40> payload{};
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>(i + 1);
    }

    bool ring_doorbell = false;
    REQUIRE(ring.push(payload, ring_doorbell));
    // write_idx wrapped across 0xFFFFFFFF -> 0x00000018
    REQUIRE(ring.header()->write_idx == 0x00000018u);
    REQUIRE(ring.readable_bytes() == 40);
    REQUIRE(ring.writable_bytes() == kCap - 40);

    // Oversized push must fail without mutating write_idx
    std::array<std::byte, 30> too_big{};
    REQUIRE_FALSE(ring.push(too_big, ring_doorbell));
    REQUIRE(ring.readable_bytes() == 40);

    std::array<std::byte, 40> out{};
    REQUIRE(ring.pop(out) == 40);
    REQUIRE(out == payload);
    REQUIRE(ring.header()->read_idx == 0x00000018u);
    REQUIRE(ring.readable_bytes() == 0);
    REQUIRE(ring.writable_bytes() == kCap);
}

TEST_CASE("SpscRingView doorbell coalescing responds to host_sleeping flag", "[abi][spsc]") {
    constexpr size_t kCap = 128;
    alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
    REQUIRE(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
    auto ring = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());

    const std::array<std::byte, 8> msg{
        std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
        std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}
    };

    bool should_ring = true;
    ring.set_host_sleeping(false);
    REQUIRE(ring.push(msg, should_ring));
    REQUIRE_FALSE(should_ring);

    ring.set_host_sleeping(true);
    REQUIRE(ring.push(msg, should_ring));
    REQUIRE(should_ring);
}

TEST_CASE("SpscRingView transfers 1,000,000 sequential 32-bit counters across two threads", "[abi][spsc]") {
    constexpr size_t kCap = 4096;
    constexpr uint32_t kCount = 1'000'000u;

    alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
    REQUIRE(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
    auto producer_ring = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());
    auto consumer_ring = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());

    std::atomic<bool> consumer_ok{true};

    std::thread producer([&]() {
        bool ring_db = false;
        for (uint32_t i = 0; i < kCount; ++i) {
            auto bytes = std::as_bytes(std::span<const uint32_t, 1>(&i, 1));
            while (!producer_ring.push(bytes, ring_db)) {
                std::this_thread::yield();
            }
        }
    });

    std::thread consumer([&]() {
        uint32_t expected = 0;
        std::array<uint32_t, 64> batch{};
        while (expected < kCount) {
            const size_t remaining_bytes = static_cast<size_t>(kCount - expected) * sizeof(uint32_t);
            const size_t max_read = std::min(batch.size() * sizeof(uint32_t), remaining_bytes);
            auto out_bytes = std::as_writable_bytes(std::span<uint32_t>(batch)).first(max_read);
            size_t got = consumer_ring.pop(out_bytes);
            if (got == 0) {
                std::this_thread::yield();
                continue;
            }
            // If a partial uint32_t was read, finish reading the rest of that word
            size_t rem = got % sizeof(uint32_t);
            while (rem != 0) {
                const size_t need = sizeof(uint32_t) - rem;
                size_t extra = consumer_ring.pop(
                    std::as_writable_bytes(std::span<uint32_t>(batch)).subspan(got, need));
                if (extra == 0) {
                    std::this_thread::yield();
                    continue;
                }
                got += extra;
                rem = got % sizeof(uint32_t);
            }
            const size_t words = got / sizeof(uint32_t);
            for (size_t i = 0; i < words; ++i) {
                if (batch[i] != expected) {
                    consumer_ok.store(false, std::memory_order_relaxed);
                    return;
                }
                ++expected;
            }
        }
    });

    producer.join();
    consumer.join();

    REQUIRE(consumer_ok.load());
    REQUIRE(consumer_ring.readable_bytes() == 0);
}

TEST_CASE("SpscRingView Dekker host_sleeping fence has zero lost wakeups under high contention", "[abi][spsc]") {
    constexpr size_t kCap = 256; // Small ring maximizes wrap and sleep/wake contention
    constexpr uint32_t kCount = 100'000u;

    alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
    REQUIRE(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
    auto producer_ring = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());
    auto consumer_ring = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());

    HANDLE wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_event != nullptr);

    std::atomic<bool> failed{false};
    std::atomic<uint64_t> sleep_cycles{0};
    std::atomic<uint64_t> doorbells_rung{0};

    // Start consumer before producer so the initial Dekker sleep/wakeup edge is exercised
    // deterministically even when an unoptimized Debug producer runs on a separate core.
    std::thread consumer([&]() {
        uint32_t expected = 0;
        while (expected < kCount) {
            uint32_t val = 0;
            const size_t got = consumer_ring.pop(std::as_writable_bytes(std::span<uint32_t, 1>(&val, 1)));
            if (got == sizeof(uint32_t)) {
                if (val != expected) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
                ++expected;
                continue;
            }
            if (got != 0) {
                // Should never observe partial 4-byte writes when ring size and pushes are 4-byte aligned.
                failed.store(true, std::memory_order_relaxed);
                return;
            }

            // Dekker protocol: set host_sleeping=1 (with seq_cst fence), re-check readable_bytes().
            consumer_ring.set_host_sleeping(true);
            if (consumer_ring.readable_bytes() >= sizeof(uint32_t)) {
                consumer_ring.set_host_sleeping(false);
                continue;
            }
            sleep_cycles.fetch_add(1, std::memory_order_release);
            const DWORD rc = WaitForSingleObject(wake_event, 5000);
            consumer_ring.set_host_sleeping(false);
            if (rc != WAIT_OBJECT_0) {
                failed.store(true, std::memory_order_relaxed);
                return;
            }
        }
    });

    std::thread producer([&]() {
        // Wait briefly for consumer to enter its first Dekker sleep before pushing item 0,
        // proving the wakeup doorbell triggers cleanly without relying on thread scheduler luck.
        const auto sleep_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (sleep_cycles.load(std::memory_order_acquire) == 0 &&
               !failed.load(std::memory_order_relaxed) &&
               std::chrono::steady_clock::now() < sleep_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        for (uint32_t i = 0; i < kCount; ++i) {
            if (failed.load(std::memory_order_relaxed)) {
                return;
            }
            bool ring_db = false;
            auto bytes = std::as_bytes(std::span<const uint32_t, 1>(&i, 1));
            while (!producer_ring.push(bytes, ring_db)) {
                if (failed.load(std::memory_order_relaxed)) {
                    return;
                }
                std::this_thread::yield();
            }
            if (ring_db) {
                doorbells_rung.fetch_add(1, std::memory_order_relaxed);
                SetEvent(wake_event);
            }
            // Periodically pause briefly so consumer hits tight Dekker sleep/recheck windows
            // across all 4 quarters of the run as well as every 64th push.
            if (i == kCount / 4u || i == kCount / 2u || i == (3u * kCount) / 4u) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else if ((i & 63u) == 0u) {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();
    CloseHandle(wake_event);

    INFO("sleep_cycles=" << sleep_cycles.load() << " doorbells_rung=" << doorbells_rung.load());
    REQUIRE_FALSE(failed.load());
    REQUIRE(consumer_ring.readable_bytes() == 0);
    REQUIRE(sleep_cycles.load() > 0);
    REQUIRE(doorbells_rung.load() > 0);
}
