// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/guest_principal.hpp"
#include "vmm/asg_aperture.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

namespace qiv::devices {

class AsgContextQuota {
public:
    struct Limits {
        uint32_t total = QIV_ASG_MAX_CONTEXTS;
        uint32_t reserved_for_system = 32u;
        uint32_t per_app_uid = 16u;
    };

    AsgContextQuota() noexcept = default;
    explicit AsgContextQuota(Limits limits) noexcept : limits_(limits) {}

    [[nodiscard]] bool try_acquire(const GuestPrincipal& who);
    void release(const GuestPrincipal& who) noexcept;

    [[nodiscard]] uint32_t system_used() const noexcept;
    [[nodiscard]] uint32_t app_used() const noexcept;
    [[nodiscard]] uint32_t uid_used(uint32_t uid) const noexcept;
    [[nodiscard]] size_t tracked_uid_count() const noexcept;

private:
    Limits limits_;
    mutable std::mutex mutex_;
    uint32_t system_used_ = 0u;
    uint32_t app_used_ = 0u;
    std::unordered_map<uint32_t, uint32_t> per_uid_;
};

// Per-context bidirectional SPSC transport passed to each 1:1 host RenderThread handler.
class AsgContextChannel {
public:
    AsgContextChannel(
        uint32_t ctx_id,
        QivAsgContextHeader* header,
        qiv::abi::SpscRingView to_host,
        qiv::abi::SpscRingView from_host,
        HANDLE wake_event,
        std::atomic<bool>* stop_flag,
        std::function<void(uint32_t)> notify_guest_fn,
        uint64_t owner_pid = 0ULL,
        GuestPrincipal principal = {});

    [[nodiscard]] uint32_t ctx_id() const noexcept { return ctx_id_; }
    [[nodiscard]] uint64_t owner_pid() const noexcept { return owner_pid_; }
    [[nodiscard]] GuestPrincipal principal() const noexcept { return principal_; }
    [[nodiscard]] QivAsgContextHeader* header() const noexcept { return header_; }
    [[nodiscard]] qiv::abi::SpscRingView& to_host() noexcept { return to_host_; }
    [[nodiscard]] qiv::abi::SpscRingView& from_host() noexcept { return from_host_; }

    // Signals the guest kernel driver via QivAsgControlPage::irq_bitmap + IOAPIC IRQ.
    void notify_guest() noexcept;

    // Sleeps until guest signals notify_bitmap[ctx_id], stop is requested, or timeout_ms elapses.
    [[nodiscard]] bool wait_for_wakeup(uint32_t timeout_ms = INFINITE) noexcept;

    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_flag_->load(std::memory_order_acquire);
    }

    [[nodiscard]] const std::atomic<bool>* stop_flag_ptr() const noexcept {
        return stop_flag_;
    }

private:
    uint32_t ctx_id_ = 0;
    uint64_t owner_pid_ = 0ULL;
    GuestPrincipal principal_{};
    QivAsgContextHeader* header_ = nullptr;
    qiv::abi::SpscRingView to_host_;
    qiv::abi::SpscRingView from_host_;
    HANDLE wake_event_ = nullptr;
    std::atomic<bool>* stop_flag_ = nullptr;
    std::function<void(uint32_t)> notify_guest_fn_;
};

class IAsgContextHandler {
public:
    virtual ~IAsgContextHandler() = default;
    virtual void run(AsgContextChannel& channel) = 0;
};

// Out-of-process GPU worker transport interface (Phase 7B.6A G1/G2).
// QivAsgDevice owns the 4 MiB pagefile section & wake_event handles and passes non-owning
// handles to the external supervisor, which duplicates them into sandboxed qiv_gpu_worker.exe.
class IAsgExternalWorker {
public:
    virtual ~IAsgExternalWorker() = default;

    [[nodiscard]] virtual std::expected<void, uint32_t> on_open_ctx(
        uint32_t ctx_id,
        uint32_t flags,
        GuestPrincipal principal,
        HANDLE section_handle,
        HANDLE wake_event) = 0;

    virtual void on_close_ctx(uint32_t ctx_id) noexcept = 0;

    [[nodiscard]] virtual bool on_query_memtrack(
        uint32_t uid,
        uint64_t& out_gl_bytes,
        uint64_t& out_gfx_bytes) noexcept = 0;
};

using RenderSessionFactory = std::function<std::unique_ptr<IAsgContextHandler>(uint32_t ctx_id)>;
using MemtrackQueryCallback =
    std::function<bool(uint32_t uid, uint64_t& out_gl_bytes, uint64_t& out_gfx_bytes)>;

// Paravirtualized Graphics Address Space host device (QIV_DEV_ASG).
// Owns the 512 MiB AsgAperture (128 x 4 MiB slots), handles CREATE_CTX / DESTROY_CTX
// over the QivBus control ring, routes per-context wakeups from notify_bitmap to 1:1
// host RenderThreads (or an out-of-process GPU worker) at 0% idle CPU, and guarantees
// full teardown + slot unmap on stop.
class QivAsgDevice {
public:
    ~QivAsgDevice();

    QivAsgDevice(const QivAsgDevice&) = delete;
    QivAsgDevice& operator=(const QivAsgDevice&) = delete;
    QivAsgDevice(QivAsgDevice&&) = delete;
    QivAsgDevice& operator=(QivAsgDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivAsgDevice>, std::string> create(
        const qiv::vmm::WhpxPartition& partition,
        qiv::vmm::QivBus& bus,
        RenderSessionFactory session_factory);

    [[nodiscard]] static std::expected<std::unique_ptr<QivAsgDevice>, std::string>
    create_with_external_worker(
        const qiv::vmm::WhpxPartition& partition,
        qiv::vmm::QivBus& bus,
        IAsgExternalWorker* external_worker);

    void start();
    void stop();

    // Fires QIV_DEV_ASG IRQ via WHvCreateTrigger when a Vulkan SyncThread fence completes.
    void signal_sync_irq(uint64_t sync_id) noexcept;
    void bump_sync_reset_epoch() noexcept;
    [[nodiscard]] uint64_t sync_irq_count() const noexcept;

    // External GPU worker IRQ delivery & fail-closed crash unwind (Phase 7B.6A G1/G6).
    void notify_guest_context_from_external(uint32_t ctx_id) noexcept;
    void fail_all_active_contexts(uint32_t host_errno) noexcept;
    void set_accepting_creates(bool accepting) noexcept;
    void set_memtrack_query_callback(MemtrackQueryCallback cb);
    [[nodiscard]] bool accepting_creates() const noexcept {
        return accepting_creates_.load(std::memory_order_acquire);
    }

    // Publishes / reads host DXGI/DWM VBlank telemetry into QivAsgControlPage::vblank
    // using a lock-free seqlock (0 IRQs, 0 extra threads).
    void publish_vblank_telemetry(const QivAsgVblankTelemetry& telemetry) noexcept;
    [[nodiscard]] QivAsgVblankTelemetry read_vblank_telemetry_snapshot() const noexcept;

    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] uint32_t active_context_count() const noexcept;
    [[nodiscard]] uint32_t uid_context_count(uint32_t uid) const noexcept;
    [[nodiscard]] uint64_t quota_denial_count() const noexcept {
        return quota_denials_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t aperture_committed_bytes() const noexcept;
    [[nodiscard]] uint8_t* slot_host_ptr(uint32_t ctx_id) const noexcept;
    [[nodiscard]] uint8_t* ctrl_ring_host_ptr() const noexcept { return bus_alloc_.ring_host_ptr; }
    [[nodiscard]] uint8_t* aux_host_ptr() const noexcept { return bus_alloc_.aux_host_ptr; }
    [[nodiscard]] QivAsgControlPage* control_page() noexcept { return ctrl_; }
    [[nodiscard]] const QivAsgControlPage* control_page() const noexcept { return ctrl_; }
    [[nodiscard]] uint32_t doorbell_offset() const noexcept { return bus_alloc_.doorbell_offset; }

private:
    struct ActiveContext {
        uint32_t ctx_id = 0;
        GuestPrincipal principal{};
        uint64_t create_req_id = 0ULL;
        HANDLE wake_event = nullptr;
        bool external = false;
        std::atomic<bool> stop_flag{false};
        std::unique_ptr<IAsgContextHandler> handler;
        std::unique_ptr<AsgContextChannel> channel;
        std::thread worker;
    };

    QivAsgDevice() = default;

    [[nodiscard]] static std::expected<std::unique_ptr<QivAsgDevice>, std::string> create_common(
        const qiv::vmm::WhpxPartition& partition,
        qiv::vmm::QivBus& bus,
        RenderSessionFactory session_factory,
        IAsgExternalWorker* external_worker);

    void dispatcher_loop();
    void handle_ctrl_request(const QivAsgCtrlReq& req);
    void handle_create_ctx(const QivAsgCtrlReq& req);
    void handle_destroy_ctx(const QivAsgCtrlReq& req);
    void handle_abort_create(const QivAsgCtrlReq& req);
    void handle_query_memtrack(const QivAsgCtrlReq& req);
    void push_ctrl_response(const QivAsgCtrlRsp& rsp);
    void destroy_context_locked(uint32_t ctx_id);
    void notify_guest_context(uint32_t ctx_id) noexcept;
    void wake_notified_contexts();

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    qiv::vmm::AsgAperture aperture_;
    RenderSessionFactory session_factory_;
    IAsgExternalWorker* external_worker_ = nullptr;
    mutable std::mutex memtrack_cb_mutex_;
    MemtrackQueryCallback memtrack_query_cb_;

    QivAsgControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> ctrl_req_ring_;
    std::optional<qiv::abi::SpscRingView> ctrl_rsp_ring_;

    HANDLE stop_event_ = nullptr;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> accepting_creates_{true};
    std::thread dispatcher_thread_;

    mutable std::mutex contexts_mutex_;
    mutable std::mutex sync_ring_mutex_;
    uint64_t fail_epoch_ = 0ULL;
    std::array<std::unique_ptr<ActiveContext>, QIV_ASG_MAX_CONTEXTS> contexts_{};
    std::atomic<uint32_t> active_ctx_count_{0};
    std::atomic<uint64_t> quota_denials_{0ULL};
    AsgContextQuota quota_{};
};

// Portable seqlock helpers operating directly on QivAsgVblankTelemetry (unit-testable without WHPX).
void write_vblank_telemetry_seqlock(
    QivAsgVblankTelemetry& dst,
    const QivAsgVblankTelemetry& src) noexcept;
[[nodiscard]] bool read_vblank_telemetry_seqlock(
    QivAsgVblankTelemetry& src,
    QivAsgVblankTelemetry& out) noexcept;

// Detects when the guest kernel booted without registering /dev/qiv_asg (e.g. QIV_ASG_VERSION
// mismatch), returning a user-facing diagnostic instead of leaving a black screen.
[[nodiscard]] std::optional<std::string> check_asg_guest_abi_ready(
    bool asg_guest_ready,
    bool peer_guest_driver_ready,
    double boot_elapsed_sec);

} // namespace qiv::devices
