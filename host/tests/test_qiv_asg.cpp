#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/device_set.hpp"
#include "devices/qiv_asg.hpp"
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
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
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

TEST_CASE("QivAsgDevice creates contexts, streams >4 MiB wrap-around, and cleans up live contexts on stop", "[asg][hw]") {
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

    // 4. Review Focus #1: Create a second context and stop QivAsgDevice abruptly without DESTROY_CTX.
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
    REQUIRE(handlers_exited.load(std::memory_order_acquire) == 2);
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
