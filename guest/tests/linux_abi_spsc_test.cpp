// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Portable Linux ASan + UBSan verification harness for QivPlayer's C11/C++23 shared ABI
// and lock-free SPSC ring (runs on ubuntu-latest CI and WSL2 without Windows/WHPX).

#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_blk_abi.h>
#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/abi/qiv_video_abi.h>
#include <qiv/thermal_power_model.hpp>
#include <qiv/video_wire_validation.hpp>
#include "hardware/qiv/vulkan/resource_tracker_qiv.hpp"

#include "qiv_vk_test_apk/jni/qiv_asg_probe.hpp"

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

    // 4. Verify S1.8 guest probe ioctl numbers and RawAsgRing interop with SpscRingView
    {
        static_assert(qiv::probe::kAsgIoctlCreateCtx == QIV_ASG_IOCTL_CREATE_CTX);
        static_assert(qiv::probe::kAsgIoctlNotify == QIV_ASG_IOCTL_NOTIFY);
        static_assert(qiv::probe::kAsgIoctlWait == QIV_ASG_IOCTL_WAIT);
        static_assert(sizeof(QivAsgVblankTelemetry) == 64u);
        static_assert(offsetof(QivAsgControlPage, vblank) == 320u);
        static_assert(offsetof(QivAsgControlPage, sync_done_head) == 384u);
        static_assert(offsetof(QivAsgControlPage, sync_reset_epoch) == 388u);
        static_assert(offsetof(QivAsgControlPage, sync_done_ids) == 392u);
        static_assert(sizeof(QivAsgSyncFenceIoctl) == 16u);
        static_assert(sizeof(QivAsgMemtrackIoctl) == 24u);
        static_assert(QIV_ASG_CTRL_QUERY_MEMTRACK == 4u);
        static_assert(sizeof(QivAsgControlPage) == 4096u);
        static_assert(QIV_ASG_VERSION == 2u);
        static_assert(QIV_ASG_IOCTL_GET_VBLANK != QIV_ASG_IOCTL_CREATE_CTX);
        static_assert(QIV_ASG_IOCTL_CREATE_SYNC_FENCE != QIV_ASG_IOCTL_GET_VBLANK);
        static_assert(QIV_ASG_IOCTL_CREATE_SYNC_FENCE != QIV_ASG_IOCTL_CREATE_CTX);
        static_assert(QIV_ASG_IOCTL_QUERY_MEMTRACK != QIV_ASG_IOCTL_CREATE_SYNC_FENCE);
        static_assert(QIV_ASG_IOCTL_QUERY_MEMTRACK != QIV_ASG_IOCTL_GET_VBLANK);
        assert(qiv_asg_memtrack_caller_allowed(0u) == 1);
        assert(qiv_asg_memtrack_caller_allowed(1000u) == 1);
        assert(qiv_asg_memtrack_caller_allowed(2000u) == 0);
        assert(qiv_asg_memtrack_caller_allowed(10100u) == 0);
        static_assert(QIV_ASG_IOCTL_GET_VBLANK != QIV_ASG_IOCTL_NOTIFY);
        static_assert(QIV_ASG_IOCTL_GET_VBLANK != QIV_ASG_IOCTL_WAIT);
        static_assert(sizeof(qiv::probe::ProbeAsgContextHeader) == sizeof(QivAsgContextHeader));
        static_assert(sizeof(qiv::probe::ProbeAsgCreateCtxIoctl) == sizeof(QivAsgCreateCtxIoctl));
        static_assert(sizeof(qiv::probe::ProbeRingHeader) == sizeof(QivRingHeader));

        constexpr size_t kCap = 256u;
        alignas(64) std::array<uint8_t, sizeof(QivRingHeader) + kCap> mem{};
        assert(qiv::abi::SpscRingView::init(mem.data(), mem.size()));
        auto host_view = qiv::abi::SpscRingView::attach(mem.data(), mem.size());
        assert(host_view.has_value());

        qiv::probe::RawAsgRing guest_ring;
        assert(guest_ring.attach(mem.data(), mem.size()));

        const auto pkt = qiv::probe::build_rc_open_cb_pkt(77u);
        assert(guest_ring.push(pkt.data(), pkt.size()) == pkt.size());
        std::vector<uint8_t> got(pkt.size(), 0u);
        assert(host_view->pop(std::as_writable_bytes(std::span<uint8_t>(got))) == pkt.size());
        assert(got == pkt);

        const int32_t rsp = -13;
        bool should_ring = false;
        assert(host_view->push(std::as_bytes(std::span<const int32_t, 1>(&rsp, 1)), should_ring));
        int32_t got_rsp = 0;
        assert(guest_ring.pop(reinterpret_cast<uint8_t*>(&got_rsp), sizeof(got_rsp)) == sizeof(got_rsp));
        assert(got_rsp == -13);
    }

    // 5. Phase 7B.4 ThermalModel + PowerSessionTracker under ASan/UBSan
    {
        const auto temps = qiv::hal::ThermalModel::temperatures();
        assert(temps.size() == 5u);
        assert(qiv::hal::ThermalModel::forecast_skin_temperature_c(10) == 32.0f);
        qiv::hal::PowerSessionTracker pt;
        const std::array<int32_t, 2> tids = {11, 22};
        const auto sid = pt.create_session(100, 10001, tids, 8'333'333);
        assert(sid.has_value());
        assert(pt.active_session_count() == 1u);
        assert(pt.close_session(*sid));
        assert(pt.active_session_count() == 0u);
    }

    // 6. Phase 7B.5 QivVideo ABI + wire/quota validation under ASan/UBSan
    {
        static_assert(QIV_DEV_VIDEO == 9);
        static_assert(sizeof(QivVideoCaps) == 64u);
        static_assert(sizeof(QivVideoControlPage) == 4096u);
        static_assert(sizeof(QivVideoReq) == 128u);
        static_assert(sizeof(QivVideoRsp) == 64u);
        static_assert(sizeof(QivVideoCreateSessionIoctl) == 48u);
        static_assert(sizeof(QivVideoSubmitIoctl) == 128u);
        QivVideoReq req{};
        req.opcode = QIV_VIDEO_OP_CREATE_SESSION;
        req.codec_id = QIV_VIDEO_CODEC_ID_AVC_DEC;
        req.width = 1920u;
        req.height = 1080u;
        assert(qiv::video::validate_create_req(req, QIV_VIDEO_CODEC_AVC_DEC) == QIV_VIDEO_STATUS_OK);
        assert(qiv::video::validate_create_req(req, 0u) == QIV_VIDEO_STATUS_ENODEV);
        qiv::video::VideoSessionQuota q;
        assert(q.try_acquire(1046u, 10050u, false));
        q.release(1046u, 10050u, false);
        assert(q.total_sessions() == 0u);
    }

    // 7. Phase 7B.6B VK_KHR_external_semaphore_fd (SYNC_FD) helper under ASan/UBSan
    {
        QivVkHostCapsPayload hc{};
        const auto exts = qiv::vk::build_honest_device_extensions(hc);
        bool has_sync_fd = false;
        for (const auto& e : exts) {
            if (std::strcmp(e.name, "VK_KHR_external_semaphore_fd") == 0 && e.spec_version == 1u) {
                has_sync_fd = true;
            }
        }
        assert(has_sync_fd);

        static std::vector<int>* g_linux_closed = nullptr;
        std::vector<int> closed;
        g_linux_closed = &closed;
        {
            qiv::vk::QivSyncFdImportHelper helper([](int fd) noexcept {
                if (g_linux_closed != nullptr) {
                    g_linux_closed->push_back(fd);
                }
            });
            helper.register_semaphore(1ULL, true);
            assert(helper.import_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
                       VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                       21) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
            assert(helper.import_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                       0u,
                       22) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
            assert(helper.import_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                       VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                       -1) == VK_SUCCESS);
            int wfd = 99;
            assert(helper.consume_for_wait(1ULL, wfd) && wfd == -1);
            assert(helper.import_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                       VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                       23) == VK_SUCCESS);
            assert(helper.import_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                       VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                       24) == VK_SUCCESS);
            int out_fd = -1;
            bool need_consume = false;
            helper.record_host_signal(1ULL, (1ULL << 48) | 5ULL);
            assert(helper.export_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                       [](uint64_t, uint32_t, int& err) noexcept {
                           err = ENOSPC;
                           return -1;
                       },
                       out_fd,
                       need_consume) == VK_ERROR_TOO_MANY_OBJECTS);
            assert(helper.export_sync_fd(
                       1ULL,
                       VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                       [](uint64_t, uint32_t, int& err) noexcept {
                           err = 0;
                           return 30;
                       },
                       out_fd,
                       need_consume) == VK_SUCCESS);
            assert(out_fd == 30 && need_consume);
        }
        assert((closed == std::vector<int>{21, 22, 23, 24}));
        g_linux_closed = nullptr;
    }

    std::printf("[Linux ABI+SPSC ASan/UBSan] PASSED (C11 ABI + TOCTOU + wrap + 500k MT ring + probe)\n");
    return 0;
}
