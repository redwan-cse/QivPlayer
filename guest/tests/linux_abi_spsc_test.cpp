// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Portable Linux ASan + UBSan verification harness for QivPlayer's C11/C++23 shared ABI
// and lock-free SPSC ring (runs on ubuntu-latest CI and WSL2 without Windows/WHPX).

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_blk_abi.h>
#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include <qiv/abi/qiv_ring.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <thread>
#include <vector>

extern "C" int qiv_abi_c11_compat_check(void);

int main() {
    if (qiv_abi_c11_compat_check() != static_cast<int>(QIV_DEV_NET)) {
        std::fprintf(stderr, "C11 ABI compatibility check failed\n");
        return 1;
    }

    // 1. Rejection of unaligned / non-power-of-two buffers
    {
        alignas(64) std::array<std::byte, sizeof(QivRingHeader) + 300> bad{};
        assert(!qiv::abi::SpscRingView::init(bad.data(), bad.size()));
        assert(!qiv::abi::SpscRingView::init(bad.data() + 1, sizeof(QivRingHeader) + 256));
    }

    // 2. TOCTOU capacity/mask tampering defense + UINT32_MAX index wrap-around
    {
        constexpr size_t kCap = 256;
        alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
        assert(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
        auto ring = qiv::abi::SpscRingView::attach(mem.data(), mem.size());
        assert(ring.has_value());

        auto* hdr = reinterpret_cast<QivRingHeader*>(mem.data());
        hdr->capacity = 0x7FFFFFFFu;
        hdr->mask = 0x7FFFFFFEu;
        hdr->write_idx = UINT32_MAX - 15u;
        hdr->read_idx = UINT32_MAX - 15u;

        std::array<std::byte, 64> src{};
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<std::byte>(i * 7u + 3u);
        }
        bool should_ring = false;
        ring->set_host_sleeping(true);
        assert(ring->push(src, should_ring));
        assert(should_ring);

        std::array<std::byte, 64> dst{};
        assert(ring->pop(dst) == dst.size());
        assert(dst == src);
        assert(ring->readable_bytes() == 0);
    }

    // 3. Multi-threaded 500,000 sequential counter transfer under ASan + UBSan
    {
        constexpr size_t kCap = 4096;
        constexpr uint32_t kCount = 500'000u;
        alignas(64) std::array<std::byte, sizeof(QivRingHeader) + kCap> mem{};
        assert(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
        auto prod = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());
        auto cons = *qiv::abi::SpscRingView::attach(mem.data(), mem.size());

        std::atomic<bool> ok{true};
        std::thread t_prod([&]() {
            bool db = false;
            for (uint32_t i = 0; i < kCount; ++i) {
                auto bytes = std::as_bytes(std::span<const uint32_t, 1>(&i, 1));
                while (!prod.push(bytes, db)) {
                    std::this_thread::yield();
                }
            }
        });
        std::thread t_cons([&]() {
            uint32_t expected = 0;
            std::array<uint32_t, 64> batch{};
            while (expected < kCount) {
                const size_t rem_bytes = static_cast<size_t>(kCount - expected) * sizeof(uint32_t);
                const size_t max_read = std::min(batch.size() * sizeof(uint32_t), rem_bytes);
                auto out = std::as_writable_bytes(std::span<uint32_t>(batch)).first(max_read);
                size_t got = cons.pop(out);
                if (got == 0) {
                    std::this_thread::yield();
                    continue;
                }
                while ((got % sizeof(uint32_t)) != 0) {
                    const size_t need = sizeof(uint32_t) - (got % sizeof(uint32_t));
                    const size_t extra = cons.pop(
                        std::as_writable_bytes(std::span<uint32_t>(batch)).subspan(got, need));
                    if (extra == 0) {
                        std::this_thread::yield();
                        continue;
                    }
                    got += extra;
                }
                for (size_t i = 0; i < got / sizeof(uint32_t); ++i) {
                    if (batch[i] != expected++) {
                        ok.store(false, std::memory_order_relaxed);
                        return;
                    }
                }
            }
        });
        t_prod.join();
        t_cons.join();
        assert(ok.load());
        assert(cons.readable_bytes() == 0);
    }

    std::printf("[Linux ABI+SPSC ASan/UBSan] PASSED (C11 ABI + TOCTOU + wrap + 500k MT ring)\n");
    return 0;
}
