#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/device_set.hpp"
#include "devices/qiv_asg.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"
#include "vmm/asg_aperture.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

class MockEchoHandler final : public qiv::devices::IAsgContextHandler {
public:
    explicit MockEchoHandler(std::atomic<uint64_t>* bytes_echoed, std::atomic<int>* exited_count)
        : bytes_echoed_(bytes_echoed), exited_count_(exited_count) {}

    void run(qiv::devices::AsgContextChannel& ch) override {
        std::vector<std::byte> buf(65536);
        while (!ch.stop_requested()) {
            const size_t n = ch.to_host().pop(buf);
            if (n == 0) {
                ch.to_host().set_host_sleeping(true);
                if (ch.to_host().readable_bytes() == 0 && !ch.stop_requested()) {
                    (void)ch.wait_for_wakeup(50);
                }
                ch.to_host().set_host_sleeping(false);
                continue;
            }
            size_t sent = 0;
            while (sent < n && !ch.stop_requested()) {
                const size_t writable = ch.from_host().writable_bytes();
                if (writable == 0) {
                    std::this_thread::yield();
                    continue;
                }
                const size_t chunk = std::min(n - sent, writable);
                bool unused_ring = false;
                if (ch.from_host().push(std::span<const std::byte>(buf.data() + sent, chunk), unused_ring)) {
                    sent += chunk;
                    ch.notify_guest();
                }
            }
            bytes_echoed_->fetch_add(sent, std::memory_order_relaxed);
        }
        exited_count_->fetch_add(1, std::memory_order_release);
    }

private:
    std::atomic<uint64_t>* bytes_echoed_;
    std::atomic<int>* exited_count_;
};

} // namespace

TEST_CASE("AsgAperture commits/decommits exact 4 MiB slots and enforces 128-slot limit", "[asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    auto ap_res = qiv::vmm::AsgAperture::create(part);
    INFO((ap_res.has_value() ? std::string("OK") : ap_res.error()));
    REQUIRE(ap_res.has_value());
    auto aperture = std::move(*ap_res);

    REQUIRE(aperture.active_slot_count() == 0u);
    REQUIRE(aperture.committed_bytes() == 0u);

    auto slot0 = aperture.allocate_slot();
    REQUIRE(slot0.has_value());
    REQUIRE(slot0->slot_id == 0u);
    REQUIRE(slot0->gpa == QIV_GPA_ASG_BASE);
    REQUIRE(slot0->size == QIV_ASG_SLOT_SIZE);
    REQUIRE(slot0->host_ptr != nullptr);
    REQUIRE(aperture.active_slot_count() == 1u);
    REQUIRE(aperture.committed_bytes() == QIV_ASG_SLOT_SIZE);

    std::memset(slot0->host_ptr, 0x5A, 4096);
    REQUIRE(slot0->host_ptr[4095] == 0x5A);

    REQUIRE(aperture.free_slot(slot0->slot_id));
    REQUIRE(aperture.active_slot_count() == 0u);
    REQUIRE(aperture.committed_bytes() == 0u);
    REQUIRE_FALSE(aperture.free_slot(slot0->slot_id));

    std::vector<uint32_t> allocated;
    allocated.reserve(QIV_ASG_MAX_CONTEXTS);
    for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
        auto s = aperture.allocate_slot();
        REQUIRE(s.has_value());
        REQUIRE(s->gpa == QIV_GPA_ASG_BASE + static_cast<uint64_t>(s->slot_id) * QIV_ASG_SLOT_SIZE);
        allocated.push_back(s->slot_id);
    }
    REQUIRE(aperture.active_slot_count() == QIV_ASG_MAX_CONTEXTS);
    REQUIRE(aperture.committed_bytes() == QIV_GPA_ASG_SIZE);
    REQUIRE_FALSE(aperture.allocate_slot().has_value());

    for (uint32_t id : allocated) {
        REQUIRE(aperture.free_slot(id));
    }
    REQUIRE(aperture.active_slot_count() == 0u);
    REQUIRE(aperture.committed_bytes() == 0u);
}

TEST_CASE("QivAsgDevice creates contexts, streams >4 MiB wrap-around, and cleans up live contexts on stop", "[devices][asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    std::atomic<int> irq_count{0};
    qiv::vmm::VirtualIoApic ioapic([&](uint32_t, uint32_t, bool, bool) {
        irq_count.fetch_add(1, std::memory_order_relaxed);
    });
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u);
    ioapic.write_mmio(0x10, 0x4Au);
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u + 1u);
    ioapic.write_mmio(0x10, 0u);

    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    std::atomic<uint64_t> bytes_echoed{0};
    std::atomic<int> handlers_exited{0};
    auto factory = [&](uint32_t) -> std::unique_ptr<qiv::devices::IAsgContextHandler> {
        return std::make_unique<MockEchoHandler>(&bytes_echoed, &handlers_exited);
    };

    auto asg_res = qiv::devices::QivAsgDevice::create(part, qbus, factory);
    INFO((asg_res.has_value() ? std::string("OK") : asg_res.error()));
    REQUIRE(asg_res.has_value());
    auto asg = std::move(*asg_res);
    asg->start();

    auto* ctrl = reinterpret_cast<QivAsgControlPage*>(asg->aux_host_ptr());
    REQUIRE(ctrl->magic == QIV_ASG_MAGIC);
    REQUIRE(ctrl->version == QIV_ASG_VERSION);
    REQUIRE(ctrl->max_contexts == QIV_ASG_MAX_CONTEXTS);
    REQUIRE(ctrl->slot_size == QIV_ASG_SLOT_SIZE);
    REQUIRE(ctrl->aperture_gpa == QIV_GPA_ASG_BASE);

    auto ctrl_req_res = qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + QIV_ASG_CTRL_REQ_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY);
    auto ctrl_rsp_res = qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + QIV_ASG_CTRL_RSP_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY);
    REQUIRE(ctrl_req_res.has_value());
    REQUIRE(ctrl_rsp_res.has_value());
    auto ctrl_req_ring = *ctrl_req_res;
    auto ctrl_rsp_ring = *ctrl_rsp_res;

    // 1. Send CREATE_CTX.
    QivAsgCtrlReq create_req{};
    create_req.opcode = QIV_ASG_CTRL_CREATE_CTX;
    create_req.req_id = 42u;
    bool ring_db = false;
    REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&create_req, 1)), ring_db));
    qbus.signal_doorbell_mmio(asg->doorbell_offset());

    QivAsgCtrlRsp create_rsp{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (ctrl_rsp_ring.readable_bytes() < sizeof(create_rsp) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&create_rsp, 1))) == sizeof(create_rsp));
    REQUIRE(create_rsp.status == 0u);
    REQUIRE(create_rsp.req_id == 42u);
    REQUIRE(create_rsp.slot_gpa >= QIV_GPA_ASG_BASE);
    REQUIRE(create_rsp.slot_gpa + create_rsp.slot_size <= QIV_GPA_ASG_BASE + QIV_GPA_ASG_SIZE);
    REQUIRE(asg->active_context_count() == 1u);
    REQUIRE(asg->aperture_committed_bytes() == QIV_ASG_SLOT_SIZE);

    uint8_t* slot_mem = asg->slot_host_ptr(create_rsp.ctx_id);
    REQUIRE(slot_mem != nullptr);
    auto* ctx_hdr = reinterpret_cast<QivAsgContextHeader*>(slot_mem);
    REQUIRE(ctx_hdr->magic == QIV_ASG_MAGIC);
    REQUIRE(ctx_hdr->ctx_id == create_rsp.ctx_id);

    auto to_host_res = qiv::abi::SpscRingView::attach(
        slot_mem + QIV_ASG_TO_HOST_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY);
    auto from_host_res = qiv::abi::SpscRingView::attach(
        slot_mem + QIV_ASG_FROM_HOST_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY);
    REQUIRE(to_host_res.has_value());
    REQUIRE(from_host_res.has_value());
    auto to_host = *to_host_res;
    auto from_host = *from_host_res;

    // 2. Review Focus #5: Stream 5 MiB across the 2 MiB to_host ring (>2 full wraps).
    constexpr size_t kTotalBytes = 5u * 1024u * 1024u;
    constexpr size_t kChunk = 32768u;
    std::vector<std::byte> tx_chunk(kChunk);
    std::vector<std::byte> rx_chunk(kChunk);
    size_t total_sent = 0;
    size_t total_recv = 0;
    uint32_t tx_seq = 0;
    uint32_t rx_seq = 0;
    const auto stream_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (total_recv < kTotalBytes && std::chrono::steady_clock::now() < stream_deadline) {
        if (total_sent < kTotalBytes && to_host.writable_bytes() >= kChunk) {
            for (size_t i = 0; i < kChunk; ++i) {
                tx_chunk[i] = static_cast<std::byte>((tx_seq + i) & 0xFFu);
            }
            bool should_notify = false;
            REQUIRE(to_host.push(tx_chunk, should_notify));
            total_sent += kChunk;
            tx_seq += static_cast<uint32_t>(kChunk);
            if (should_notify) {
                std::atomic_ref<uint64_t>(ctrl->notify_bitmap[create_rsp.ctx_id / 64u])
                    .fetch_or(1ULL << (create_rsp.ctx_id % 64u), std::memory_order_release);
                qbus.signal_doorbell_mmio(asg->doorbell_offset());
            }
        }
        const size_t got = from_host.pop(rx_chunk);
        if (got > 0) {
            for (size_t i = 0; i < got; ++i) {
                REQUIRE(rx_chunk[i] == static_cast<std::byte>((rx_seq + i) & 0xFFu));
            }
            total_recv += got;
            rx_seq += static_cast<uint32_t>(got);
        } else {
            std::this_thread::yield();
        }
    }
    REQUIRE(total_recv == kTotalBytes);
    REQUIRE(bytes_echoed.load(std::memory_order_relaxed) == kTotalBytes);
    REQUIRE(irq_count.load(std::memory_order_relaxed) > 0);

    // 3. Explicit DESTROY_CTX releases slot & joins thread.
    QivAsgCtrlReq destroy_req{};
    destroy_req.opcode = QIV_ASG_CTRL_DESTROY_CTX;
    destroy_req.ctx_id = create_rsp.ctx_id;
    destroy_req.req_id = 43u;
    REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&destroy_req, 1)), ring_db));
    qbus.signal_doorbell_mmio(asg->doorbell_offset());

    QivAsgCtrlRsp destroy_rsp{};
    const auto d_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (ctrl_rsp_ring.readable_bytes() < sizeof(destroy_rsp) &&
           std::chrono::steady_clock::now() < d_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&destroy_rsp, 1))) == sizeof(destroy_rsp));
    REQUIRE(destroy_rsp.status == 0u);
    REQUIRE(asg->active_context_count() == 0u);
    REQUIRE(asg->aperture_committed_bytes() == 0u);
    REQUIRE(handlers_exited.load(std::memory_order_acquire) == 1);

    // 4. S1.2: ABORT_CREATE destroys the context created by req_id, and returns 0 when absent.
    {
        QivAsgCtrlReq orphan_create{};
        orphan_create.opcode = QIV_ASG_CTRL_CREATE_CTX;
        orphan_create.req_id = 440u;
        orphan_create.arg0 = 500u;   // tgid
        orphan_create.arg1 = 10123u; // app uid
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&orphan_create, 1)), ring_db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp orphan_rsp{};
        const auto dl_oc = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(orphan_rsp) &&
               std::chrono::steady_clock::now() < dl_oc) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&orphan_rsp, 1))) == sizeof(orphan_rsp));
        REQUIRE(orphan_rsp.status == 0u);
        REQUIRE(asg->active_context_count() == 1u);

        QivAsgCtrlReq abort_req{};
        abort_req.opcode = QIV_ASG_CTRL_ABORT_CREATE;
        abort_req.req_id = 441u;
        abort_req.arg0 = 440u; // abandoned CREATE_CTX req_id
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&abort_req, 1)), ring_db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp abort_rsp{};
        const auto dl_ab = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(abort_rsp) &&
               std::chrono::steady_clock::now() < dl_ab) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&abort_rsp, 1))) == sizeof(abort_rsp));
        REQUIRE(abort_rsp.status == 0u);
        REQUIRE(abort_rsp.req_id == 441u);
        REQUIRE(asg->active_context_count() == 0u);
        REQUIRE(asg->aperture_committed_bytes() == 0u);

        // Repeat ABORT_CREATE with non-existent req_id still returns status 0.
        abort_req.req_id = 442u;
        abort_req.arg0 = 999999u;
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&abort_req, 1)), ring_db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        const auto dl_ab2 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(abort_rsp) &&
               std::chrono::steady_clock::now() < dl_ab2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&abort_rsp, 1))) == sizeof(abort_rsp));
        REQUIRE(abort_rsp.status == 0u);
    }

    // 5. S1.2: Reject uid > 32 bits with EINVAL (22), enforce per-app-uid cap (16 -> EMFILE 24),
    // and verify system uid (1000) still succeeds.
    {
        QivAsgCtrlReq bad_uid{};
        bad_uid.opcode = QIV_ASG_CTRL_CREATE_CTX;
        bad_uid.req_id = 450u;
        bad_uid.arg0 = 500u;
        bad_uid.arg1 = (1ULL << 32);
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&bad_uid, 1)), ring_db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp bad_rsp{};
        const auto dl_bu = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(bad_rsp) &&
               std::chrono::steady_clock::now() < dl_bu) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&bad_rsp, 1))) == sizeof(bad_rsp));
        REQUIRE(bad_rsp.status == 22u); // EINVAL
        REQUIRE(asg->active_context_count() == 0u);

        std::vector<uint32_t> app_ctxs;
        for (uint32_t i = 0; i < 16u; ++i) {
            QivAsgCtrlReq r{};
            r.opcode = QIV_ASG_CTRL_CREATE_CTX;
            r.req_id = 500u + i;
            r.arg0 = 600u;
            r.arg1 = 10200u;
            REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&r, 1)), ring_db));
            qbus.signal_doorbell_mmio(asg->doorbell_offset());
            QivAsgCtrlRsp rp{};
            const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (ctrl_rsp_ring.readable_bytes() < sizeof(rp) &&
                   std::chrono::steady_clock::now() < dl) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&rp, 1))) == sizeof(rp));
            REQUIRE(rp.status == 0u);
            app_ctxs.push_back(rp.ctx_id);
        }
        REQUIRE(asg->active_context_count() == 16u);

        // 17th context for same app uid must be refused with EMFILE (24).
        QivAsgCtrlReq over_req{};
        over_req.opcode = QIV_ASG_CTRL_CREATE_CTX;
        over_req.req_id = 520u;
        over_req.arg0 = 600u;
        over_req.arg1 = 10200u;
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&over_req, 1)), ring_db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp over_rsp{};
        const auto dl_ov = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(over_rsp) &&
               std::chrono::steady_clock::now() < dl_ov) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&over_rsp, 1))) == sizeof(over_rsp));
        REQUIRE(over_rsp.status == 24u); // EMFILE
        REQUIRE(asg->active_context_count() == 16u);

        // System uid (1000) still succeeds while app uid 10200 is at its cap.
        QivAsgCtrlReq sys_req{};
        sys_req.opcode = QIV_ASG_CTRL_CREATE_CTX;
        sys_req.req_id = 521u;
        sys_req.arg0 = 200u;
        sys_req.arg1 = 1000u;
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&sys_req, 1)), ring_db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp sys_rsp{};
        const auto dl_sys = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(sys_rsp) &&
               std::chrono::steady_clock::now() < dl_sys) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&sys_rsp, 1))) == sizeof(sys_rsp));
        REQUIRE(sys_rsp.status == 0u);
        REQUIRE(asg->active_context_count() == 17u);
        app_ctxs.push_back(sys_rsp.ctx_id);

        // Clean up the 17 contexts (16 app + 1 system).
        for (uint32_t i = 0; i < app_ctxs.size(); ++i) {
            QivAsgCtrlReq dr{};
            dr.opcode = QIV_ASG_CTRL_DESTROY_CTX;
            dr.ctx_id = app_ctxs[i];
            dr.req_id = 600u + i;
            REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&dr, 1)), ring_db));
            qbus.signal_doorbell_mmio(asg->doorbell_offset());
            QivAsgCtrlRsp drp{};
            const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (ctrl_rsp_ring.readable_bytes() < sizeof(drp) &&
                   std::chrono::steady_clock::now() < dl) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&drp, 1))) == sizeof(drp));
            REQUIRE(drp.status == 0u);
        }
        REQUIRE(asg->active_context_count() == 0u);
    }

    // 6. Review Focus #1: Create a second context and stop QivAsgDevice abruptly without DESTROY_CTX.
    create_req.req_id = 44u;
    REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&create_req, 1)), ring_db));
    qbus.signal_doorbell_mmio(asg->doorbell_offset());
    const auto c2_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (ctrl_rsp_ring.readable_bytes() < sizeof(create_rsp) &&
           std::chrono::steady_clock::now() < c2_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&create_rsp, 1))) == sizeof(create_rsp));
    REQUIRE(create_rsp.status == 0u);
    REQUIRE(asg->active_context_count() == 1u);

    asg->stop();
    REQUIRE(asg->active_context_count() == 0u);
    REQUIRE(asg->aperture_committed_bytes() == 0u);
    REQUIRE(handlers_exited.load(std::memory_order_acquire) == 20);
}

TEST_CASE("QivAsgDevice::stop signals live contexts before joining dispatcher to prevent shutdown deadlock", "[devices][asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    // Reproduce the 4-thread shutdown deadlock observed during soak teardown:
    //  1. Session A holds a shared backend lock and waits for channel stop_requested()
    //     (modeling QivHostRingIOStream::writeFully() on a full reply ring after VM stop).
    //  2. Session B exits its main loop on DESTROY_CTX and blocks acquiring that same
    //     shared backend lock during teardown.
    //  3. The ASG dispatcher thread processes DESTROY_CTX for B and blocks in worker.join().
    //  4. The main thread calls QivAsgDevice::stop(), which must signal Session A BEFORE
    //     joining dispatcher_thread_ so A releases the shared lock, B finishes teardown,
    //     and stop() returns promptly without deadlocking.
    std::mutex shared_backend_mu;
    std::atomic<bool> session_a_holding_lock{false};
    std::atomic<bool> session_b_running{false};
    std::atomic<bool> session_b_entering_teardown{false};
    std::atomic<bool> force_unblock_a{false};
    std::atomic<int> session_a_exited{0};
    std::atomic<int> session_b_exited{0};
    std::atomic<int> created_count{0};

    class LockHoldingHandler final : public qiv::devices::IAsgContextHandler {
    public:
        LockHoldingHandler(
            std::mutex* mu,
            std::atomic<bool>* holding,
            std::atomic<bool>* force_unblock,
            std::atomic<int>* exited)
            : mu_(mu), holding_(holding), force_unblock_(force_unblock), exited_(exited) {}

        void run(qiv::devices::AsgContextChannel& ch) override {
            {
                std::lock_guard lock(*mu_);
                holding_->store(true, std::memory_order_release);
                while (!ch.stop_requested() && !force_unblock_->load(std::memory_order_acquire)) {
                    (void)ch.wait_for_wakeup(10);
                }
            }
            exited_->fetch_add(1, std::memory_order_release);
        }

    private:
        std::mutex* mu_;
        std::atomic<bool>* holding_;
        std::atomic<bool>* force_unblock_;
        std::atomic<int>* exited_;
    };

    class LockTeardownHandler final : public qiv::devices::IAsgContextHandler {
    public:
        LockTeardownHandler(
            std::mutex* mu,
            std::atomic<bool>* running,
            std::atomic<bool>* entering_teardown,
            std::atomic<int>* exited)
            : mu_(mu), running_(running), entering_teardown_(entering_teardown), exited_(exited) {}

        void run(qiv::devices::AsgContextChannel& ch) override {
            running_->store(true, std::memory_order_release);
            while (!ch.stop_requested()) {
                (void)ch.wait_for_wakeup(10);
            }
            entering_teardown_->store(true, std::memory_order_release);
            {
                std::lock_guard lock(*mu_);
            }
            exited_->fetch_add(1, std::memory_order_release);
        }

    private:
        std::mutex* mu_;
        std::atomic<bool>* running_;
        std::atomic<bool>* entering_teardown_;
        std::atomic<int>* exited_;
    };

    auto factory = [&](uint32_t) -> std::unique_ptr<qiv::devices::IAsgContextHandler> {
        const int idx = created_count.fetch_add(1, std::memory_order_relaxed);
        if (idx == 0) {
            return std::make_unique<LockHoldingHandler>(
                &shared_backend_mu, &session_a_holding_lock, &force_unblock_a, &session_a_exited);
        }
        return std::make_unique<LockTeardownHandler>(
            &shared_backend_mu, &session_b_running, &session_b_entering_teardown, &session_b_exited);
    };

    auto asg_res = qiv::devices::QivAsgDevice::create(part, qbus, factory);
    REQUIRE(asg_res.has_value());
    auto asg = std::move(*asg_res);
    asg->start();

    auto ctrl_req_res = qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + QIV_ASG_CTRL_REQ_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY);
    auto ctrl_rsp_res = qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + QIV_ASG_CTRL_RSP_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY);
    REQUIRE(ctrl_req_res.has_value());
    REQUIRE(ctrl_rsp_res.has_value());
    auto ctrl_req_ring = *ctrl_req_res;
    auto ctrl_rsp_ring = *ctrl_rsp_res;

    auto send_and_recv = [&](const QivAsgCtrlReq& req) -> QivAsgCtrlRsp {
        bool db = false;
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&req, 1)), db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp rsp{};
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(rsp) &&
               std::chrono::steady_clock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&rsp, 1))) == sizeof(rsp));
        return rsp;
    };

    QivAsgCtrlReq req_a{};
    req_a.opcode = QIV_ASG_CTRL_CREATE_CTX;
    req_a.req_id = 1001u;
    const QivAsgCtrlRsp rsp_a = send_and_recv(req_a);
    REQUIRE(rsp_a.status == 0u);

    const auto dl_a = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!session_a_holding_lock.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < dl_a) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(session_a_holding_lock.load(std::memory_order_acquire));

    QivAsgCtrlReq req_b{};
    req_b.opcode = QIV_ASG_CTRL_CREATE_CTX;
    req_b.req_id = 1002u;
    const QivAsgCtrlRsp rsp_b = send_and_recv(req_b);
    REQUIRE(rsp_b.status == 0u);

    const auto dl_b = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!session_b_running.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < dl_b) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(session_b_running.load(std::memory_order_acquire));

    // Dispatch DESTROY_CTX for Session B so dispatcher_thread_ blocks inside worker.join()
    // while Session B blocks on shared_backend_mu held by Session A.
    QivAsgCtrlReq destroy_b{};
    destroy_b.opcode = QIV_ASG_CTRL_DESTROY_CTX;
    destroy_b.req_id = 1003u;
    destroy_b.ctx_id = rsp_b.ctx_id;
    bool db = false;
    REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&destroy_b, 1)), db));
    qbus.signal_doorbell_mmio(asg->doorbell_offset());

    const auto dl_teardown = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!session_b_entering_teardown.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < dl_teardown) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(session_b_entering_teardown.load(std::memory_order_acquire));
    // Give dispatcher_thread_ a brief moment to enter worker.join() on Session B.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Call asg->stop() on a separate thread with a 2s watchdog so a regression fails cleanly
    // instead of hanging the test runner indefinitely.
    std::atomic<bool> stop_done{false};
    std::thread stop_thread([&]() {
        asg->stop();
        stop_done.store(true, std::memory_order_release);
    });

    const auto dl_stop = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!stop_done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < dl_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool stopped_without_deadlock = stop_done.load(std::memory_order_acquire);
    if (!stopped_without_deadlock) {
        // Emergency cleanup unblock ONLY after detecting the deadlock so join() does not hang.
        force_unblock_a.store(true, std::memory_order_release);
    }
    stop_thread.join();

    REQUIRE(stopped_without_deadlock);
    REQUIRE(session_a_exited.load(std::memory_order_acquire) == 1);
    REQUIRE(session_b_exited.load(std::memory_order_acquire) == 1);
    REQUIRE(asg->active_context_count() == 0u);
    REQUIRE(asg->aperture_committed_bytes() == 0u);
}

TEST_CASE("Guest Linux 6.1 driver registers /dev/qiv_asg on live WHPX boot", "[asg][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    const auto bzimage = root / "build" / "guest" / "bzImage";
    const auto initramfs = root / "build" / "guest" / "initramfs.cpio.gz";
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = bzimage;
    vcfg.initramfs_path = initramfs;
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 512ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    std::atomic<uint64_t> echoed{0};
    std::atomic<int> exited{0};
    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.asg_session_factory = [&](uint32_t) {
        return std::make_unique<MockEchoHandler>(&echoed, &exited);
    };
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    devices->start();
    vm->start();

    auto wait_for_serial = [&](const std::string& needle, int timeout_ms) -> bool {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            {
                std::lock_guard lock(serial_mu);
                if (serial_log.find(needle) != std::string::npos) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 5000));
    const std::string cmd = "if [ -c /dev/qiv_asg ]; then printf 'QIV_ASG_NODE_%s\\n' OK; else printf 'QIV_ASG_NODE_%s\\n' MISSING; fi\n";
    vm->send_serial_input(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd.data()), cmd.size()));

    const bool got_reply = wait_for_serial("QIV_ASG_NODE_OK", 1500) ||
                           wait_for_serial("QIV_ASG_NODE_MISSING", 1500);
    vm->request_stop();
    vm->join();
    devices->stop();
    devices.reset();
    vm.reset();

    INFO(serial_log);
    REQUIRE(got_reply);
    REQUIRE(serial_log.find("QIV_ASG_NODE_OK") != std::string::npos);
}

TEST_CASE("ASG ABI v2 bumps version to 2 and defines ABORT_CREATE", "[devices][asg][s1_1]") {
    REQUIRE(QIV_ASG_VERSION == 2u);
    REQUIRE(QIV_ASG_CTRL_ABORT_CREATE == 3u);
    REQUIRE(sizeof(QivAsgCtrlReq) == 64u);
    REQUIRE(sizeof(QivAsgCtrlRsp) == 64u);

    // Ready guest driver never triggers an ABI mismatch diagnostic.
    REQUIRE_FALSE(qiv::devices::check_asg_guest_abi_ready(true, false, 0.0).has_value());
    REQUIRE_FALSE(qiv::devices::check_asg_guest_abi_ready(true, true, 30.0).has_value());

    // Within grace periods, still waiting for kernel initcalls.
    REQUIRE_FALSE(qiv::devices::check_asg_guest_abi_ready(false, false, 4.9).has_value());
    REQUIRE_FALSE(qiv::devices::check_asg_guest_abi_ready(false, true, 4.9).has_value());
    REQUIRE_FALSE(qiv::devices::check_asg_guest_abi_ready(false, false, 14.9).has_value());

    // Peer driver up >= 5s while ASG never became ready -> clear ABI mismatch diagnostic.
    const auto peer_err = qiv::devices::check_asg_guest_abi_ready(false, true, 5.0);
    REQUIRE(peer_err.has_value());
    REQUIRE(peer_err->find("Guest image ABI mismatch") != std::string::npos);
    REQUIRE(peer_err->find("QIV_ASG_VERSION=2") != std::string::npos);

    // Hard timeout >= 15s without ASG guest_ready -> clear ABI mismatch diagnostic.
    const auto hard_err = qiv::devices::check_asg_guest_abi_ready(false, false, 15.0);
    REQUIRE(hard_err.has_value());
    REQUIRE(hard_err->find("Guest image ABI mismatch") != std::string::npos);
}

TEST_CASE("ASG context quota caps each app uid and keeps a system reserve", "[devices][asg][f8]") {
    using qiv::devices::AsgContextQuota;
    using qiv::devices::GuestPrincipal;

    AsgContextQuota q({.total = 8u, .reserved_for_system = 2u, .per_app_uid = 3u});
    const GuestPrincipal app_a{.uid = 10123u, .tgid = 500u};
    const GuestPrincipal app_b{.uid = 10124u, .tgid = 600u};
    const GuestPrincipal app_c{.uid = 10125u, .tgid = 700u};
    const GuestPrincipal sf{.uid = 1000u, .tgid = 200u};
    const GuestPrincipal user10_sys{.uid = 1001000u, .tgid = 210u};
    const GuestPrincipal user10_app{.uid = 1010123u, .tgid = 710u};

    REQUIRE(sf.is_system());
    REQUIRE(user10_sys.is_system());
    REQUIRE_FALSE(app_a.is_system());
    REQUIRE_FALSE(user10_app.is_system());

    for (int i = 0; i < 3; ++i) {
        REQUIRE(q.try_acquire(app_a));
    }
    REQUIRE_FALSE(q.try_acquire(app_a)); // own cap

    for (int i = 0; i < 3; ++i) {
        REQUIRE(q.try_acquire(app_b));
    }
    REQUIRE_FALSE(q.try_acquire(app_c)); // app pool (8 - 2 = 6) is full

    REQUIRE(q.try_acquire(sf));
    REQUIRE(q.try_acquire(user10_sys)); // system reserve was still there
    REQUIRE_FALSE(q.try_acquire(sf));   // total cap reached

    q.release(app_a);
    REQUIRE(q.try_acquire(app_a));

    // Releasing everything returns counters and tracked_uid_count to zero.
    for (int i = 0; i < 3; ++i) {
        q.release(app_a);
        q.release(app_b);
    }
    q.release(sf);
    q.release(user10_sys);
    REQUIRE(q.system_used() == 0u);
    REQUIRE(q.app_used() == 0u);
    REQUIRE(q.tracked_uid_count() == 0u);
}

TEST_CASE("QivAsgVblankTelemetry ABI layout, seqlock coherence and DWM timing query", "[devices][asg][vblank]") {
    static_assert(sizeof(QivAsgVblankTelemetry) == 64u);
    static_assert(offsetof(QivAsgControlPage, vblank) == 320u);
    static_assert(sizeof(QivAsgControlPage) == 4096u);
    static_assert(QIV_ASG_VERSION == 2u);

    QivAsgControlPage page{};
    std::memset(&page, 0, sizeof(page));

    QivAsgVblankTelemetry input{};
    input.flags = QIV_ASG_VBLANK_FLAG_VALID | QIV_ASG_VBLANK_FLAG_VSYNC | QIV_ASG_VBLANK_FLAG_IDLE_CAP;
    input.host_vblank_ns = 123'456'789ULL;
    input.host_period_ns = 8'333'333ULL;
    input.host_vblank_count = 7ULL;
    input.target_refresh_hz = 15u;
    input.host_qpc_now_ns = 125'000'000ULL;

    qiv::devices::write_vblank_telemetry_seqlock(page.vblank, input);
    REQUIRE((page.vblank.seq & 1u) == 0u);
    REQUIRE(page.vblank.seq == 2u);

    QivAsgVblankTelemetry snap{};
    REQUIRE(qiv::devices::read_vblank_telemetry_seqlock(page.vblank, snap));
    REQUIRE((snap.seq & 1u) == 0u);
    REQUIRE(snap.flags == input.flags);
    REQUIRE(snap.host_vblank_ns == input.host_vblank_ns);
    REQUIRE(snap.host_period_ns == input.host_period_ns);
    REQUIRE(snap.host_vblank_count == 7ULL);
    REQUIRE(snap.target_refresh_hz == 15u);
    REQUIRE(snap.host_qpc_now_ns == input.host_qpc_now_ns);

    // Out-of-range target_refresh_hz clamps cleanly; odd seq fails closed without hanging.
    input.target_refresh_hz = 999u;
    input.host_vblank_count = 8ULL;
    qiv::devices::write_vblank_telemetry_seqlock(page.vblank, input);
    REQUIRE(qiv::devices::read_vblank_telemetry_seqlock(page.vblank, snap));
    REQUIRE(snap.seq == 4u);
    REQUIRE(snap.host_vblank_count == 8ULL);
    REQUIRE(snap.target_refresh_hz == 240u);

    page.vblank.seq = 5u; // simulate stalled/hostile odd seqlock writer
    REQUIRE_FALSE(qiv::devices::read_vblank_telemetry_seqlock(page.vblank, snap));

    // D3D11SwapChain::query_vblank_timing must always return a bounded period and phase < period.
    const qiv::shell::D3D11SwapChain default_sc;
    const auto timing = default_sc.query_vblank_timing(120u);
    REQUIRE(timing.period_ns >= 4'166'667ULL);
    REQUIRE(timing.period_ns <= 100'000'000ULL);
    REQUIRE(timing.phase_ns < timing.period_ns);
    REQUIRE(timing.qpc_ns > 0ULL);

    // Review Fix #5: read_vblank_telemetry_seqlock takes non-const ref (zero const_cast UB)
    // and concurrent writer/reader produces zero torn snapshots.
    static_assert(
        std::is_same_v<
            decltype(&qiv::devices::read_vblank_telemetry_seqlock),
            bool (*)(QivAsgVblankTelemetry&, QivAsgVblankTelemetry&) noexcept>);

    std::memset(&page, 0, sizeof(page));
    std::atomic<bool> writer_done{false};
    std::atomic<uint64_t> coherent_reads{0ULL};
    std::atomic<uint64_t> torn_reads{0ULL};
    constexpr uint64_t kPeriod = 8'333'333ULL;

    std::thread writer([&]() {
        for (uint64_t i = 1ULL; i <= 10'000ULL; ++i) {
            QivAsgVblankTelemetry w{};
            w.flags = QIV_ASG_VBLANK_FLAG_VALID;
            w.host_period_ns = kPeriod;
            w.host_vblank_count = i;
            w.host_vblank_ns = i * kPeriod;
            w.target_refresh_hz = 120u;
            w.host_qpc_now_ns = i * kPeriod + 100ULL;
            qiv::devices::write_vblank_telemetry_seqlock(page.vblank, w);
        }
        writer_done.store(true, std::memory_order_release);
    });
    std::thread reader([&]() {
        while (!writer_done.load(std::memory_order_acquire)) {
            QivAsgVblankTelemetry r{};
            if (qiv::devices::read_vblank_telemetry_seqlock(page.vblank, r)) {
                if ((r.seq & 1u) != 0u) {
                    torn_reads.fetch_add(1ULL, std::memory_order_relaxed);
                } else if (r.host_vblank_count > 0ULL &&
                           (r.host_vblank_ns != r.host_vblank_count * r.host_period_ns ||
                            r.host_qpc_now_ns != r.host_vblank_ns + 100ULL)) {
                    torn_reads.fetch_add(1ULL, std::memory_order_relaxed);
                } else {
                    coherent_reads.fetch_add(1ULL, std::memory_order_relaxed);
                }
            }
        }
    });
    writer.join();
    reader.join();
    REQUIRE(torn_reads.load() == 0ULL);
    REQUIRE(coherent_reads.load() > 0ULL);

    // Static check: writer uses acq_rel exchange + seq_cst fence before payload stores and zero const_cast.
    {
        const std::filesystem::path p = std::filesystem::path(QIV_SOURCE_DIR) / "host/devices/qiv_asg.cpp";
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string src = oss.str();
        REQUIRE(src.find("seq_ref.exchange(odd_seq, std::memory_order_acq_rel)") != std::string::npos);
        REQUIRE(src.find("const_cast<QivAsgVblankTelemetry&>") == std::string::npos);
    }
}

TEST_CASE("AsgAperture backs each 4 MiB slot with an unnamed duplicatable pagefile section", "[asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    auto ap_res = qiv::vmm::AsgAperture::create(part);
    INFO((ap_res.has_value() ? std::string("OK") : ap_res.error()));
    REQUIRE(ap_res.has_value());
    auto aperture = std::move(*ap_res);

    auto slot0 = aperture.allocate_slot();
    REQUIRE(slot0.has_value());
    REQUIRE(slot0->slot_id == 0u);
    REQUIRE(slot0->gpa == QIV_GPA_ASG_BASE);
    REQUIRE(slot0->host_ptr != nullptr);
    REQUIRE(slot0->section_handle != nullptr);
    REQUIRE(slot0->section_handle != INVALID_HANDLE_VALUE);
    REQUIRE(aperture.slot_section_handle(slot0->slot_id) == slot0->section_handle);

    // Map an independent second view from the section handle (simulating qiv_gpu_worker.exe)
    // and verify bidirectional shared physical page visibility.
    void* peer_view = MapViewOfFile(
        slot0->section_handle,
        FILE_MAP_READ | FILE_MAP_WRITE,
        0,
        0,
        static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE));
    REQUIRE(peer_view != nullptr);
    auto* peer_bytes = static_cast<uint8_t*>(peer_view);

    slot0->host_ptr[0] = 0xABu;
    slot0->host_ptr[QIV_ASG_SLOT_SIZE - 1u] = 0xCDu;
    REQUIRE(peer_bytes[0] == 0xABu);
    REQUIRE(peer_bytes[QIV_ASG_SLOT_SIZE - 1u] == 0xCDu);

    peer_bytes[4096] = 0x7Eu;
    REQUIRE(slot0->host_ptr[4096] == 0x7Eu);
    REQUIRE(UnmapViewOfFile(peer_view) != 0);

    // Slot 1 must have a distinct section handle that does not alias slot 0.
    auto slot1 = aperture.allocate_slot();
    REQUIRE(slot1.has_value());
    REQUIRE(slot1->slot_id == 1u);
    REQUIRE(slot1->section_handle != nullptr);
    REQUIRE(slot1->section_handle != slot0->section_handle);
    REQUIRE(slot1->host_ptr[0] == 0x00u);

    // Freeing slot 0 preserves its 4 MiB placeholder so immediate re-allocation reuses slot 0 cleanly.
    REQUIRE(aperture.free_slot(slot0->slot_id));
    REQUIRE(aperture.slot_section_handle(0u) == nullptr);
    auto slot0_reused = aperture.allocate_slot();
    REQUIRE(slot0_reused.has_value());
    REQUIRE(slot0_reused->slot_id == 0u);
    REQUIRE(slot0_reused->gpa == QIV_GPA_ASG_BASE);
    REQUIRE(slot0_reused->section_handle != nullptr);
    REQUIRE(slot0_reused->host_ptr[0] == 0x00u); // freshly zeroed on reallocation

    REQUIRE(aperture.free_slot(slot0_reused->slot_id));
    REQUIRE(aperture.free_slot(slot1->slot_id));
    REQUIRE(aperture.active_slot_count() == 0u);
    REQUIRE(aperture.committed_bytes() == 0u);
}

namespace {

class MockExternalAsgWorker final : public qiv::devices::IAsgExternalWorker {
public:
    struct OpenedCtx {
        uint32_t ctx_id = 0u;
        uint32_t flags = 0u;
        qiv::devices::GuestPrincipal principal{};
        HANDLE section_handle = nullptr;
        HANDLE wake_event = nullptr;
    };

    std::expected<void, uint32_t> on_open_ctx(
        uint32_t ctx_id,
        uint32_t flags,
        qiv::devices::GuestPrincipal principal,
        HANDLE section_handle,
        HANDLE wake_event) override {
        std::lock_guard lock(mu_);
        if (reject_open_errno_ != 0u) {
            return std::unexpected(reject_open_errno_);
        }
        opened_.push_back(OpenedCtx{ctx_id, flags, principal, section_handle, wake_event});
        return {};
    }

    void on_close_ctx(uint32_t ctx_id) noexcept override {
        std::lock_guard lock(mu_);
        closed_.push_back(ctx_id);
    }

    bool on_query_memtrack(
        uint32_t uid,
        uint64_t& out_gl_bytes,
        uint64_t& out_gfx_bytes) noexcept override {
        std::lock_guard lock(mu_);
        queried_uids_.push_back(uid);
        if (auto it = memtrack_by_uid_.find(uid); it != memtrack_by_uid_.end()) {
            out_gl_bytes = it->second.first;
            out_gfx_bytes = it->second.second;
            return true;
        }
        out_gl_bytes = 0ULL;
        out_gfx_bytes = 0ULL;
        return true;
    }

    std::vector<OpenedCtx> opened() const {
        std::lock_guard lock(mu_);
        return opened_;
    }

    std::vector<uint32_t> closed() const {
        std::lock_guard lock(mu_);
        return closed_;
    }

    mutable std::mutex mu_;
    uint32_t reject_open_errno_ = 0u;
    std::vector<OpenedCtx> opened_;
    std::vector<uint32_t> closed_;
    std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> memtrack_by_uid_;
    std::vector<uint32_t> queried_uids_;
};

} // namespace

TEST_CASE("QivAsgDevice external worker mode, fail_all_active_contexts EPIPE unwind, and create pause", "[devices][asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    std::atomic<int> irq_count{0};
    qiv::vmm::VirtualIoApic ioapic([&](uint32_t, uint32_t, bool, bool) {
        irq_count.fetch_add(1, std::memory_order_relaxed);
    });
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u);
    ioapic.write_mmio(0x10, 0x4Au);
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u + 1u);
    ioapic.write_mmio(0x10, 0u);

    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    MockExternalAsgWorker ext_worker;
    auto asg_res = qiv::devices::QivAsgDevice::create_with_external_worker(part, qbus, &ext_worker);
    INFO((asg_res.has_value() ? std::string("OK") : asg_res.error()));
    REQUIRE(asg_res.has_value());
    auto asg = std::move(*asg_res);
    asg->start();

    auto* ctrl = reinterpret_cast<QivAsgControlPage*>(asg->aux_host_ptr());
    auto ctrl_req_ring = *qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + QIV_ASG_CTRL_REQ_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY);
    auto ctrl_rsp_ring = *qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + QIV_ASG_CTRL_RSP_OFFSET,
        sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY);

    auto send_rpc = [&](const QivAsgCtrlReq& req) -> QivAsgCtrlRsp {
        bool db = false;
        REQUIRE(ctrl_req_ring.push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&req, 1)), db));
        qbus.signal_doorbell_mmio(asg->doorbell_offset());
        QivAsgCtrlRsp rsp{};
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (ctrl_rsp_ring.readable_bytes() < sizeof(rsp) &&
               std::chrono::steady_clock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(ctrl_rsp_ring.pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&rsp, 1))) == sizeof(rsp));
        return rsp;
    };

    // 1. Pausing creates returns EAGAIN (11) without invoking external worker.
    asg->set_accepting_creates(false);
    {
        QivAsgCtrlReq req{};
        req.opcode = QIV_ASG_CTRL_CREATE_CTX;
        req.req_id = 100u;
        req.arg0 = 700u;
        req.arg1 = 10200u;
        const auto rsp = send_rpc(req);
        REQUIRE(rsp.status == 11u); // EAGAIN
        REQUIRE(ext_worker.opened().empty());
        REQUIRE(asg->active_context_count() == 0u);
    }

    // 2. Resuming creates invokes external worker with valid section & wake_event handles.
    asg->set_accepting_creates(true);
    uint32_t ctx_id = 0u;
    {
        QivAsgCtrlReq req{};
        req.opcode = QIV_ASG_CTRL_CREATE_CTX;
        req.flags = 1u;
        req.req_id = 101u;
        req.arg0 = 701u;
        req.arg1 = 10201u;
        const auto rsp = send_rpc(req);
        REQUIRE(rsp.status == 0u);
        ctx_id = rsp.ctx_id;
        REQUIRE(asg->active_context_count() == 1u);
        const auto opened = ext_worker.opened();
        REQUIRE(opened.size() == 1u);
        REQUIRE(opened[0].ctx_id == ctx_id);
        REQUIRE(opened[0].flags == 1u);
        REQUIRE(opened[0].principal.tgid == 701u);
        REQUIRE(opened[0].principal.uid == 10201u);
        REQUIRE(opened[0].section_handle != nullptr);
        REQUIRE(opened[0].wake_event != nullptr);
    }

    // 3. External worker IRQ notification sets irq_bitmap and raises IOAPIC IRQ.
    const int irqs_before = irq_count.load(std::memory_order_relaxed);
    asg->notify_guest_context_from_external(ctx_id);
    REQUIRE(irq_count.load(std::memory_order_relaxed) > irqs_before);
    REQUIRE((ctrl->irq_bitmap[ctx_id / 64u] & (1ULL << (ctx_id % 64u))) != 0ULL);

    // 4. fail_all_active_contexts(EPIPE=32) marks slot ERROR + EPIPE and notifies guest.
    ctrl->irq_bitmap[0] = 0ULL;
    ctrl->irq_bitmap[1] = 0ULL;
    asg->fail_all_active_contexts(32u);
    auto* hdr = reinterpret_cast<QivAsgContextHeader*>(asg->slot_host_ptr(ctx_id));
    REQUIRE(hdr != nullptr);
    REQUIRE(hdr->state == QIV_ASG_CTX_STATE_ERROR);
    REQUIRE(hdr->host_error == 32u);
    REQUIRE((ctrl->irq_bitmap[ctx_id / 64u] & (1ULL << (ctx_id % 64u))) != 0ULL);

    // 5. QIV_ASG_CTRL_QUERY_MEMTRACK routes through IAsgExternalWorker::on_query_memtrack.
    {
        {
            std::lock_guard lock(ext_worker.mu_);
            ext_worker.memtrack_by_uid_[10201u] = {4ULL * 1024ULL * 1024ULL, 12ULL * 1024ULL * 1024ULL};
        }
        QivAsgCtrlReq req{};
        req.opcode = QIV_ASG_CTRL_QUERY_MEMTRACK;
        req.req_id = 102u;
        req.arg0 = 10201u;
        const auto rsp = send_rpc(req);
        REQUIRE(rsp.status == 0u);
        REQUIRE(rsp.arg0 == 4ULL * 1024ULL * 1024ULL);
        REQUIRE(rsp.arg1 == 12ULL * 1024ULL * 1024ULL);

        // Unknown UID returns 0, 0 cleanly.
        req.req_id = 103u;
        req.arg0 = 10999u;
        const auto rsp_zero = send_rpc(req);
        REQUIRE(rsp_zero.status == 0u);
        REQUIRE(rsp_zero.arg0 == 0ULL);
        REQUIRE(rsp_zero.arg1 == 0ULL);

        // Out-of-range UID (> UINT32_MAX) rejected with EINVAL (22).
        req.req_id = 104u;
        req.arg0 = (1ULL << 40);
        const auto rsp_bad = send_rpc(req);
        REQUIRE(rsp_bad.status == 22u);
    }

    // 6. DESTROY_CTX invokes on_close_ctx and frees slot & quota cleanly.
    {
        QivAsgCtrlReq req{};
        req.opcode = QIV_ASG_CTRL_DESTROY_CTX;
        req.ctx_id = ctx_id;
        req.req_id = 105u;
        const auto rsp = send_rpc(req);
        REQUIRE(rsp.status == 0u);
        REQUIRE(asg->active_context_count() == 0u);
        REQUIRE(asg->aperture_committed_bytes() == 0u);
        const auto closed = ext_worker.closed();
        REQUIRE(closed.size() == 1u);
        REQUIRE(closed[0] == ctx_id);
    }

    asg->stop();
}

TEST_CASE("QivAsgDevice sync_done_ids 64-entry wrap and sync_reset_epoch bump on crash unwind", "[devices][asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    std::atomic<int> irq_count{0};
    qiv::vmm::VirtualIoApic ioapic([&](uint32_t, uint32_t, bool, bool) {
        irq_count.fetch_add(1, std::memory_order_relaxed);
    });
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u);
    ioapic.write_mmio(0x10, 0x4Au);
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u + 1u);
    ioapic.write_mmio(0x10, 0u);
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto asg_res = qiv::devices::QivAsgDevice::create(
        part, qbus, [](uint32_t) -> std::unique_ptr<qiv::devices::IAsgContextHandler> { return nullptr; });
    REQUIRE(asg_res.has_value());
    auto asg = std::move(*asg_res);
    auto* ctrl = asg->control_page();
    REQUIRE(ctrl != nullptr);

    // Push 100 sync completions through the 64-entry ring -> wraps cleanly and retains latest 64.
    for (uint64_t i = 0ULL; i < 100ULL; ++i) {
        asg->signal_sync_irq(1000ULL + i);
    }
    REQUIRE(ctrl->sync_done_head == 100u);
    REQUIRE(ctrl->sync_irq_count == 100ULL);
    REQUIRE(ctrl->last_signaled_sync_id == 1099ULL);
    REQUIRE(ctrl->sync_done_ids[99u & (QIV_ASG_SYNC_RING_SIZE - 1u)] == 1099ULL);
    REQUIRE(ctrl->sync_done_ids[36u & (QIV_ASG_SYNC_RING_SIZE - 1u)] == 1036ULL);
    REQUIRE(irq_count.load(std::memory_order_relaxed) >= 100);

    // Explicit epoch bump and fail_all_active_contexts both advance sync_reset_epoch + raise IRQ.
    REQUIRE(ctrl->sync_reset_epoch == 0u);
    const int irqs_before_epoch = irq_count.load(std::memory_order_relaxed);
    asg->bump_sync_reset_epoch();
    REQUIRE(ctrl->sync_reset_epoch == 1u);
    REQUIRE(irq_count.load(std::memory_order_relaxed) > irqs_before_epoch);

    asg->fail_all_active_contexts(32u);
    REQUIRE(ctrl->sync_reset_epoch == 2u);
}

TEST_CASE("QivAsg sync fence quota enforces 64 per-fh and 512 global caps", "[devices][asg]") {
    REQUIRE(qiv_asg_sync_quota_allows(0u, 0u) == 1);
    REQUIRE(qiv_asg_sync_quota_allows(QIV_ASG_MAX_FENCES_PER_FH - 1u, QIV_ASG_MAX_FENCES_GLOBAL - 1u) == 1);
    REQUIRE(qiv_asg_sync_quota_allows(QIV_ASG_MAX_FENCES_PER_FH, 0u) == 0);
    REQUIRE(qiv_asg_sync_quota_allows(0u, QIV_ASG_MAX_FENCES_GLOBAL) == 0);
    REQUIRE(qiv_asg_sync_quota_allows(QIV_ASG_MAX_FENCES_PER_FH, QIV_ASG_MAX_FENCES_GLOBAL) == 0);
}

TEST_CASE("QivAsg sync_id ownership validator binds high 16 bits to ctx_id + 1 and non-zero seq", "[devices][asg]") {
    // Valid IDs: ((ctx_id + 1) << 48) | non-zero 48-bit sequence.
    REQUIRE(qiv_asg_sync_id_owned_by_ctx((1ULL << 48) | 1ULL, 0u) == 1);
    REQUIRE(qiv_asg_sync_id_owned_by_ctx((128ULL << 48) | 0xCAFEULL, 127u) == 1);

    // Reject zero sync_id, zero sequence, or mismatched ctx_id (cross-context snooping).
    REQUIRE(qiv_asg_sync_id_owned_by_ctx(0ULL, 0u) == 0);
    REQUIRE(qiv_asg_sync_id_owned_by_ctx(1ULL << 48, 0u) == 0);
    REQUIRE(qiv_asg_sync_id_owned_by_ctx((2ULL << 48) | 1ULL, 0u) == 0);
    REQUIRE(qiv_asg_sync_id_owned_by_ctx((1ULL << 48) | 1ULL, 1u) == 0);
    REQUIRE(qiv_asg_sync_id_owned_by_ctx(42ULL, 0u) == 0);
}

TEST_CASE("QivAsgDevice aborts mid-flight CREATE_CTX cleanly if fail_all_active_contexts races with on_open_ctx", "[devices][asg][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    struct RacingWorker final : public qiv::devices::IAsgExternalWorker {
        qiv::devices::QivAsgDevice* asg = nullptr;
        std::atomic<uint32_t> open_calls{0u};
        std::atomic<uint32_t> close_calls{0u};

        std::expected<void, uint32_t> on_open_ctx(
            uint32_t, uint32_t, qiv::devices::GuestPrincipal, HANDLE, HANDLE) override {
            open_calls.fetch_add(1u, std::memory_order_relaxed);
            // Simulate worker crash racing AFTER on_open_ctx starts and BEFORE handle_create_ctx inserts slot.
            if (asg != nullptr) {
                asg->set_accepting_creates(false);
                asg->fail_all_active_contexts(32u);
            }
            return {};
        }
        void on_close_ctx(uint32_t) noexcept override {
            close_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        bool on_query_memtrack(uint32_t, uint64_t&, uint64_t&) noexcept override {
            return false;
        }
    } racer;

    auto asg_res = qiv::devices::QivAsgDevice::create_with_external_worker(part, qbus, &racer);
    REQUIRE(asg_res.has_value());
    auto asg = std::move(*asg_res);
    racer.asg = asg.get();
    asg->start();

    auto* ctrl = asg->control_page();
    auto req_ring = qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + ctrl->ctrl_req_offset, ctrl->ctrl_req_size);
    auto rsp_ring = qiv::abi::SpscRingView::attach(
        asg->ctrl_ring_host_ptr() + ctrl->ctrl_rsp_offset, ctrl->ctrl_rsp_size);
    REQUIRE(req_ring.has_value());
    REQUIRE(rsp_ring.has_value());

    QivAsgCtrlReq req{};
    req.opcode = QIV_ASG_CTRL_CREATE_CTX;
    req.req_id = 777u;
    req.arg0 = 500u;
    req.arg1 = 10050u;
    bool unused_ring = false;
    REQUIRE(req_ring->push(std::as_bytes(std::span<const QivAsgCtrlReq, 1>(&req, 1)), unused_ring));
    qbus.signal_doorbell_mmio(asg->doorbell_offset());

    QivAsgCtrlRsp rsp{};
    bool got = false;
    for (int i = 0; i < 200; ++i) {
        if (rsp_ring->readable_bytes() >= sizeof(rsp)) {
            REQUIRE(rsp_ring->pop(std::as_writable_bytes(std::span<QivAsgCtrlRsp, 1>(&rsp, 1))) == sizeof(rsp));
            got = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(got);
    REQUIRE(racer.open_calls.load(std::memory_order_relaxed) == 1u);
    // Must reject with EAGAIN/EPIPE instead of storing a dead ACTIVE slot!
    REQUIRE(rsp.status == 11u);
    REQUIRE(asg->active_context_count() == 0u);
    REQUIRE(asg->aperture_committed_bytes() == 0u);

    asg->stop();
}
