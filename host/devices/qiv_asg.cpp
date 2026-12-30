// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_asg.hpp"

#include <bit>
#include <cstring>
#include <limits>
#include <utility>

namespace qiv::devices {

bool AsgContextQuota::try_acquire(const GuestPrincipal& who) {
    std::lock_guard lock(mutex_);
    if (system_used_ + app_used_ >= limits_.total) {
        return false;
    }
    if (who.is_system()) {
        ++system_used_;
        return true;
    }
    const uint32_t app_pool_cap =
        (limits_.total > limits_.reserved_for_system) ? (limits_.total - limits_.reserved_for_system) : 0u;
    const auto it = per_uid_.find(who.uid);
    const uint32_t mine = (it != per_uid_.end()) ? it->second : 0u;
    if (mine >= limits_.per_app_uid || app_used_ >= app_pool_cap) {
        return false;
    }
    per_uid_[who.uid] = mine + 1u;
    ++app_used_;
    return true;
}

void AsgContextQuota::release(const GuestPrincipal& who) noexcept {
    std::lock_guard lock(mutex_);
    if (who.is_system()) {
        if (system_used_ > 0u) {
            --system_used_;
        }
        return;
    }
    const auto it = per_uid_.find(who.uid);
    if (it == per_uid_.end()) {
        return;
    }
    if (it->second <= 1u) {
        per_uid_.erase(it);
    } else {
        --(it->second);
    }
    if (app_used_ > 0u) {
        --app_used_;
    }
}

uint32_t AsgContextQuota::system_used() const noexcept {
    std::lock_guard lock(mutex_);
    return system_used_;
}

uint32_t AsgContextQuota::app_used() const noexcept {
    std::lock_guard lock(mutex_);
    return app_used_;
}

uint32_t AsgContextQuota::uid_used(uint32_t uid) const noexcept {
    std::lock_guard lock(mutex_);
    const auto it = per_uid_.find(uid);
    return (it != per_uid_.end()) ? it->second : 0u;
}

size_t AsgContextQuota::tracked_uid_count() const noexcept {
    std::lock_guard lock(mutex_);
    return per_uid_.size();
}

AsgContextChannel::AsgContextChannel(
    uint32_t ctx_id,
    QivAsgContextHeader* header,
    qiv::abi::SpscRingView to_host,
    qiv::abi::SpscRingView from_host,
    HANDLE wake_event,
    std::atomic<bool>* stop_flag,
    std::function<void(uint32_t)> notify_guest_fn,
    uint64_t owner_pid,
    GuestPrincipal principal)
    : ctx_id_(ctx_id),
      owner_pid_(owner_pid),
      principal_(principal),
      header_(header),
      to_host_(to_host),
      from_host_(from_host),
      wake_event_(wake_event),
      stop_flag_(stop_flag),
      notify_guest_fn_(std::move(notify_guest_fn)) {}

void AsgContextChannel::notify_guest() noexcept {
    if (notify_guest_fn_) {
        notify_guest_fn_(ctx_id_);
    }
}

bool AsgContextChannel::wait_for_wakeup(uint32_t timeout_ms) noexcept {
    if (stop_requested() || wake_event_ == nullptr) {
        return false;
    }
    const DWORD res = WaitForSingleObject(wake_event_, timeout_ms);
    return res == WAIT_OBJECT_0 && !stop_requested();
}

QivAsgDevice::~QivAsgDevice() {
    stop();
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::expected<std::unique_ptr<QivAsgDevice>, std::string> QivAsgDevice::create(
    const qiv::vmm::WhpxPartition& partition,
    qiv::vmm::QivBus& bus,
    RenderSessionFactory session_factory) {
    if (!session_factory) {
        return std::unexpected("QivAsgDevice::create: session_factory must be non-null");
    }
    return create_common(partition, bus, std::move(session_factory), nullptr);
}

std::expected<std::unique_ptr<QivAsgDevice>, std::string> QivAsgDevice::create_with_external_worker(
    const qiv::vmm::WhpxPartition& partition,
    qiv::vmm::QivBus& bus,
    IAsgExternalWorker* external_worker) {
    if (external_worker == nullptr) {
        return std::unexpected("QivAsgDevice::create_with_external_worker: external_worker must be non-null");
    }
    return create_common(partition, bus, {}, external_worker);
}

std::expected<std::unique_ptr<QivAsgDevice>, std::string> QivAsgDevice::create_common(
    const qiv::vmm::WhpxPartition& partition,
    qiv::vmm::QivBus& bus,
    RenderSessionFactory session_factory,
    IAsgExternalWorker* external_worker) {
    auto ap_res = qiv::vmm::AsgAperture::create(partition);
    if (!ap_res.has_value()) {
        return std::unexpected(ap_res.error());
    }

    auto bus_res = bus.register_device(
        QIV_DEV_ASG,
        QIV_ASG_CTRL_RING_TOTAL_SIZE,
        QIV_ASG_CTRL_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivAsgDevice>(new QivAsgDevice());
    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;
    dev->aperture_ = std::move(*ap_res);
    dev->session_factory_ = std::move(session_factory);
    dev->external_worker_ = external_worker;

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (dev->stop_event_ == nullptr) {
        return std::unexpected("QivAsgDevice::create: CreateEventW(stop_event) failed");
    }

    constexpr size_t kCtrlRingTotalBytes = sizeof(QivRingHeader) + QIV_ASG_CTRL_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(
            dev->bus_alloc_.ring_host_ptr + QIV_ASG_CTRL_REQ_OFFSET, kCtrlRingTotalBytes) ||
        !qiv::abi::SpscRingView::init(
            dev->bus_alloc_.ring_host_ptr + QIV_ASG_CTRL_RSP_OFFSET, kCtrlRingTotalBytes)) {
        return std::unexpected("QivAsgDevice::create: failed to initialize control SPSC rings");
    }
    auto req_ring = qiv::abi::SpscRingView::attach(
        dev->bus_alloc_.ring_host_ptr + QIV_ASG_CTRL_REQ_OFFSET, kCtrlRingTotalBytes);
    auto rsp_ring = qiv::abi::SpscRingView::attach(
        dev->bus_alloc_.ring_host_ptr + QIV_ASG_CTRL_RSP_OFFSET, kCtrlRingTotalBytes);
    if (!req_ring.has_value() || !rsp_ring.has_value()) {
        return std::unexpected("QivAsgDevice::create: failed to attach control SPSC rings");
    }
    dev->ctrl_req_ring_.emplace(*req_ring);
    dev->ctrl_rsp_ring_.emplace(*rsp_ring);

    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_ASG_CTRL_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivAsgControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_ASG_MAGIC;
    dev->ctrl_->version = QIV_ASG_VERSION;
    dev->ctrl_->max_contexts = QIV_ASG_MAX_CONTEXTS;
    dev->ctrl_->aperture_gpa = QIV_GPA_ASG_BASE;
    dev->ctrl_->aperture_size = QIV_GPA_ASG_SIZE;
    dev->ctrl_->slot_size = QIV_ASG_SLOT_SIZE;
    dev->ctrl_->ctrl_req_offset = QIV_ASG_CTRL_REQ_OFFSET;
    dev->ctrl_->ctrl_req_size = static_cast<uint32_t>(kCtrlRingTotalBytes);
    dev->ctrl_->ctrl_rsp_offset = QIV_ASG_CTRL_RSP_OFFSET;
    dev->ctrl_->ctrl_rsp_size = static_cast<uint32_t>(kCtrlRingTotalBytes);
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);

    return dev;
}

void QivAsgDevice::start() {
    if (dispatcher_thread_.joinable()) {
        return;
    }
    stop_flag_.store(false, std::memory_order_release);
    if (stop_event_ != nullptr) {
        ResetEvent(stop_event_);
    }
    dispatcher_thread_ = std::thread([this]() { dispatcher_loop(); });
}

void QivAsgDevice::stop() {
    {
        std::lock_guard lock(contexts_mutex_);
        stop_flag_.store(true, std::memory_order_release);
        // Signal every live RenderThread BEFORE joining dispatcher_thread_.
        // If dispatcher_thread_ is blocked inside destroy_context_locked() waiting
        // for a RenderThread whose teardown needs a lock held by another context
        // polling stop_requested(), waking all live contexts here breaks the cycle.
        for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
            if (contexts_[i]) {
                contexts_[i]->stop_flag.store(true, std::memory_order_release);
                if (contexts_[i]->wake_event != nullptr) {
                    SetEvent(contexts_[i]->wake_event);
                }
            }
        }
    }
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (dispatcher_thread_.joinable()) {
        dispatcher_thread_.join();
    }

    // Now that dispatcher_thread_ has exited, no new contexts can be created.
    // Signal every live RenderThread to stop, join it, and decommit its 4 MiB slot.
    std::array<std::unique_ptr<ActiveContext>, QIV_ASG_MAX_CONTEXTS> to_destroy{};
    {
        std::lock_guard lock(contexts_mutex_);
        for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
            if (contexts_[i]) {
                contexts_[i]->stop_flag.store(true, std::memory_order_release);
                if (contexts_[i]->wake_event != nullptr) {
                    SetEvent(contexts_[i]->wake_event);
                }
                to_destroy[i] = std::move(contexts_[i]);
            }
        }
    }

    for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
        if (!to_destroy[i]) {
            continue;
        }
        if (to_destroy[i]->external && external_worker_ != nullptr) {
            external_worker_->on_close_ctx(i);
        } else if (to_destroy[i]->worker.joinable()) {
            to_destroy[i]->worker.join();
        }
        if (to_destroy[i]->wake_event != nullptr) {
            CloseHandle(to_destroy[i]->wake_event);
            to_destroy[i]->wake_event = nullptr;
        }
        const GuestPrincipal principal = to_destroy[i]->principal;
        to_destroy[i].reset();
        (void)aperture_.free_slot(i);
        quota_.release(principal);
        active_ctx_count_.fetch_sub(1u, std::memory_order_release);
    }
}

void QivAsgDevice::notify_guest_context_from_external(uint32_t ctx_id) noexcept {
    notify_guest_context(ctx_id);
}

void QivAsgDevice::set_accepting_creates(bool accepting) noexcept {
    accepting_creates_.store(accepting, std::memory_order_release);
}

void QivAsgDevice::set_memtrack_query_callback(MemtrackQueryCallback cb) {
    std::lock_guard lock(memtrack_cb_mutex_);
    memtrack_query_cb_ = std::move(cb);
}

void QivAsgDevice::fail_all_active_contexts(uint32_t host_errno) noexcept {
    std::array<uint32_t, QIV_ASG_MAX_CONTEXTS> active_ids{};
    size_t count = 0u;
    {
        std::lock_guard lock(contexts_mutex_);
        ++fail_epoch_;
        for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
            if (!contexts_[i]) {
                continue;
            }
            if (uint8_t* ptr = aperture_.slot_host_ptr(i); ptr != nullptr) {
                auto* hdr = reinterpret_cast<QivAsgContextHeader*>(ptr + QIV_ASG_CTX_HEADER_OFFSET);
                std::atomic_ref<uint32_t>(hdr->host_error).store(host_errno, std::memory_order_release);
                std::atomic_ref<uint32_t>(hdr->state).store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
            }
            contexts_[i]->stop_flag.store(true, std::memory_order_release);
            if (contexts_[i]->wake_event != nullptr) {
                SetEvent(contexts_[i]->wake_event);
            }
            active_ids[count++] = i;
        }
    }
    for (size_t k = 0; k < count; ++k) {
        notify_guest_context(active_ids[k]);
    }
    // Always advance sync_reset_epoch so any pending guest dma_fence/sync_file waits from
    // the crashed GPU worker immediately error-signal (-EPIPE) instead of hanging.
    bump_sync_reset_epoch();
}

void QivAsgDevice::signal_sync_irq(uint64_t sync_id) noexcept {
    if (ctrl_ == nullptr || bus_ == nullptr) {
        return;
    }
    {
        std::lock_guard lock(sync_ring_mutex_);
        std::atomic_ref<uint32_t> head_ref(ctrl_->sync_done_head);
        const uint32_t head = head_ref.load(std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(ctrl_->sync_done_ids[head & (QIV_ASG_SYNC_RING_SIZE - 1u)])
            .store(sync_id, std::memory_order_relaxed);
        head_ref.store(head + 1u, std::memory_order_release);
        std::atomic_ref<uint64_t>(ctrl_->last_signaled_sync_id).store(sync_id, std::memory_order_release);
        std::atomic_ref<uint64_t>(ctrl_->sync_irq_count).fetch_add(1ULL, std::memory_order_release);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    bus_->raise_device_irq(bus_alloc_.slot);
}

void QivAsgDevice::bump_sync_reset_epoch() noexcept {
    if (ctrl_ == nullptr || bus_ == nullptr) {
        return;
    }
    {
        std::lock_guard lock(sync_ring_mutex_);
        std::atomic_ref<uint32_t>(ctrl_->sync_reset_epoch).fetch_add(1u, std::memory_order_acq_rel);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    bus_->raise_device_irq(bus_alloc_.slot);
}

uint64_t QivAsgDevice::sync_irq_count() const noexcept {
    if (ctrl_ == nullptr) {
        return 0ULL;
    }
    return std::atomic_ref<uint64_t>(ctrl_->sync_irq_count).load(std::memory_order_acquire);
}

void write_vblank_telemetry_seqlock(
    QivAsgVblankTelemetry& dst,
    const QivAsgVblankTelemetry& src) noexcept {
    std::atomic_ref<uint32_t> seq_ref(dst.seq);
    uint32_t cur = seq_ref.load(std::memory_order_relaxed);
    if ((cur & 1u) != 0u) {
        ++cur;
    }
    const uint32_t odd_seq = cur + 1u;
    const uint32_t even_seq = cur + 2u;

    uint32_t target_hz = src.target_refresh_hz;
    if (target_hz > 0u) {
        if (target_hz < 10u) {
            target_hz = 10u;
        } else if (target_hz > 240u) {
            target_hz = 240u;
        }
    }

    // Acquire-release exchange + seq_cst fence formally prevents subsequent relaxed payload
    // stores from hoisting above the odd-sequence marker on weakly ordered architectures.
    (void)seq_ref.exchange(odd_seq, std::memory_order_acq_rel);
    std::atomic_thread_fence(std::memory_order_seq_cst);

    std::atomic_ref<uint32_t>(dst.flags).store(src.flags, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(dst.host_vblank_ns).store(src.host_vblank_ns, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(dst.host_period_ns).store(src.host_period_ns, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(dst.host_vblank_count).store(src.host_vblank_count, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(dst.target_refresh_hz).store(target_hz, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(dst.reserved0).store(0u, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(dst.host_qpc_now_ns).store(src.host_qpc_now_ns, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(dst.reserved1[0]).store(0ULL, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(dst.reserved1[1]).store(0ULL, std::memory_order_relaxed);

    std::atomic_thread_fence(std::memory_order_release);
    seq_ref.store(even_seq, std::memory_order_release);
}

bool read_vblank_telemetry_seqlock(
    QivAsgVblankTelemetry& src,
    QivAsgVblankTelemetry& out) noexcept {
    std::atomic_ref<uint32_t> seq_ref(src.seq);
    for (uint32_t retry = 0u; retry < 16u; ++retry) {
        const uint32_t seq1 = seq_ref.load(std::memory_order_acquire);
        if ((seq1 & 1u) != 0u) {
            continue;
        }
        QivAsgVblankTelemetry tmp{};
        tmp.seq = seq1;
        tmp.flags = std::atomic_ref<uint32_t>(src.flags).load(std::memory_order_relaxed);
        tmp.host_vblank_ns = std::atomic_ref<uint64_t>(src.host_vblank_ns).load(std::memory_order_relaxed);
        tmp.host_period_ns = std::atomic_ref<uint64_t>(src.host_period_ns).load(std::memory_order_relaxed);
        tmp.host_vblank_count = std::atomic_ref<uint64_t>(src.host_vblank_count).load(std::memory_order_relaxed);
        tmp.target_refresh_hz = std::atomic_ref<uint32_t>(src.target_refresh_hz).load(std::memory_order_relaxed);
        tmp.reserved0 = 0u;
        tmp.host_qpc_now_ns = std::atomic_ref<uint64_t>(src.host_qpc_now_ns).load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t seq2 = seq_ref.load(std::memory_order_relaxed);
        if (seq1 == seq2) {
            out = tmp;
            return true;
        }
    }
    return false;
}

void QivAsgDevice::publish_vblank_telemetry(const QivAsgVblankTelemetry& telemetry) noexcept {
    if (ctrl_ == nullptr) {
        return;
    }
    write_vblank_telemetry_seqlock(ctrl_->vblank, telemetry);
}

QivAsgVblankTelemetry QivAsgDevice::read_vblank_telemetry_snapshot() const noexcept {
    QivAsgVblankTelemetry out{};
    if (ctrl_ == nullptr) {
        return out;
    }
    if (!read_vblank_telemetry_seqlock(ctrl_->vblank, out)) {
        return QivAsgVblankTelemetry{};
    }
    return out;
}

bool QivAsgDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

uint32_t QivAsgDevice::active_context_count() const noexcept {
    return active_ctx_count_.load(std::memory_order_acquire);
}

uint32_t QivAsgDevice::uid_context_count(uint32_t uid) const noexcept {
    return quota_.uid_used(uid);
}

uint64_t QivAsgDevice::aperture_committed_bytes() const noexcept {
    return aperture_.committed_bytes();
}

uint8_t* QivAsgDevice::slot_host_ptr(uint32_t ctx_id) const noexcept {
    return aperture_.slot_host_ptr(ctx_id);
}

void QivAsgDevice::notify_guest_context(uint32_t ctx_id) noexcept {
    if (ctx_id >= QIV_ASG_MAX_CONTEXTS || ctrl_ == nullptr || bus_ == nullptr) {
        return;
    }
    const size_t word = ctx_id / 64u;
    const uint64_t bit = 1ULL << (ctx_id % 64u);
    std::atomic_ref<uint64_t>(ctrl_->irq_bitmap[word]).fetch_or(bit, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    bus_->raise_device_irq(bus_alloc_.slot);
}

void QivAsgDevice::push_ctrl_response(const QivAsgCtrlRsp& rsp) {
    bool unused_ring = false;
    const auto bytes = std::as_bytes(std::span<const QivAsgCtrlRsp, 1>(&rsp, 1));
    while (!stop_flag_.load(std::memory_order_acquire)) {
        if (ctrl_rsp_ring_->push(bytes, unused_ring)) {
            std::atomic_ref<uint32_t>(ctrl_->ctrl_irq_pending).store(1u, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            bus_->raise_device_irq(bus_alloc_.slot);
            return;
        }
        std::this_thread::yield();
    }
}

void QivAsgDevice::handle_create_ctx(const QivAsgCtrlReq& req) {
    QivAsgCtrlRsp rsp{};
    rsp.opcode = QIV_ASG_CTRL_CREATE_CTX;
    rsp.req_id = req.req_id;

    if (!accepting_creates_.load(std::memory_order_acquire)) {
        rsp.status = 11u; // EAGAIN (GPU worker restarting)
        push_ctrl_response(rsp);
        return;
    }

    if (req.arg1 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        rsp.status = 22u; // EINVAL
        push_ctrl_response(rsp);
        return;
    }

    const GuestPrincipal principal{
        .uid = static_cast<uint32_t>(req.arg1),
        .tgid = static_cast<uint32_t>(req.arg0),
    };
    if (!quota_.try_acquire(principal)) {
        quota_denials_.fetch_add(1ULL, std::memory_order_relaxed);
        rsp.status = 24u; // EMFILE
        push_ctrl_response(rsp);
        return;
    }

    auto slot_res = aperture_.allocate_slot();
    if (!slot_res.has_value()) {
        quota_.release(principal);
        rsp.status = 12u; // ENOMEM
        push_ctrl_response(rsp);
        return;
    }

    const auto slot = *slot_res;
    std::unique_ptr<IAsgContextHandler> handler;
    if (external_worker_ == nullptr) {
        handler = session_factory_(slot.slot_id);
        if (!handler) {
            (void)aperture_.free_slot(slot.slot_id);
            quota_.release(principal);
            rsp.status = 22u; // EINVAL
            push_ctrl_response(rsp);
            return;
        }
    }

    HANDLE wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (wake_event == nullptr) {
        (void)aperture_.free_slot(slot.slot_id);
        quota_.release(principal);
        rsp.status = 12u;
        push_ctrl_response(rsp);
        return;
    }

    constexpr size_t kToHostTotal = sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY;
    constexpr size_t kFromHostTotal = sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(slot.host_ptr + QIV_ASG_TO_HOST_OFFSET, kToHostTotal) ||
        !qiv::abi::SpscRingView::init(slot.host_ptr + QIV_ASG_FROM_HOST_OFFSET, kFromHostTotal)) {
        CloseHandle(wake_event);
        (void)aperture_.free_slot(slot.slot_id);
        quota_.release(principal);
        rsp.status = 22u;
        push_ctrl_response(rsp);
        return;
    }
    auto to_host = qiv::abi::SpscRingView::attach(slot.host_ptr + QIV_ASG_TO_HOST_OFFSET, kToHostTotal);
    auto from_host = qiv::abi::SpscRingView::attach(slot.host_ptr + QIV_ASG_FROM_HOST_OFFSET, kFromHostTotal);
    if (!to_host.has_value() || !from_host.has_value()) {
        CloseHandle(wake_event);
        (void)aperture_.free_slot(slot.slot_id);
        quota_.release(principal);
        rsp.status = 22u;
        push_ctrl_response(rsp);
        return;
    }

    auto* hdr = reinterpret_cast<QivAsgContextHeader*>(slot.host_ptr + QIV_ASG_CTX_HEADER_OFFSET);
    std::memset(hdr, 0, sizeof(*hdr));
    hdr->magic = QIV_ASG_MAGIC;
    hdr->version = QIV_ASG_VERSION;
    hdr->ctx_id = slot.slot_id;
    hdr->state = QIV_ASG_CTX_STATE_ACTIVE;
    hdr->flags = req.flags;
    hdr->to_host_offset = QIV_ASG_TO_HOST_OFFSET;
    hdr->to_host_size = static_cast<uint32_t>(kToHostTotal);
    hdr->from_host_offset = QIV_ASG_FROM_HOST_OFFSET;
    hdr->from_host_size = static_cast<uint32_t>(kFromHostTotal);

    auto ctx = std::make_unique<ActiveContext>();
    ctx->ctx_id = slot.slot_id;
    ctx->principal = principal;
    ctx->create_req_id = req.req_id;
    ctx->wake_event = wake_event;
    ctx->external = (external_worker_ != nullptr);

    uint64_t fail_epoch_before = 0ULL;
    {
        std::lock_guard lock(contexts_mutex_);
        fail_epoch_before = fail_epoch_;
    }

    if (external_worker_ != nullptr) {
        auto ext_res = external_worker_->on_open_ctx(
            slot.slot_id, req.flags, principal, slot.section_handle, wake_event);
        if (!ext_res.has_value()) {
            CloseHandle(wake_event);
            (void)aperture_.free_slot(slot.slot_id);
            quota_.release(principal);
            rsp.status = (ext_res.error() != 0u) ? ext_res.error() : 11u;
            push_ctrl_response(rsp);
            return;
        }
    } else {
        ctx->handler = std::move(handler);
        ctx->channel = std::make_unique<AsgContextChannel>(
            slot.slot_id,
            hdr,
            *to_host,
            *from_host,
            wake_event,
            &ctx->stop_flag,
            [this](uint32_t id) { notify_guest_context(id); },
            req.arg0,
            principal);

        ActiveContext* const raw_ctx = ctx.get();
        ctx->worker = std::thread([raw_ctx]() {
            raw_ctx->handler->run(*raw_ctx->channel);
        });
    }

    bool raced_reset = false;
    {
        std::lock_guard lock(contexts_mutex_);
        if (external_worker_ != nullptr &&
            (stop_flag_.load(std::memory_order_acquire) ||
             !accepting_creates_.load(std::memory_order_acquire) ||
             fail_epoch_ != fail_epoch_before)) {
            raced_reset = true;
        } else {
            if (stop_flag_.load(std::memory_order_acquire)) {
                ctx->stop_flag.store(true, std::memory_order_release);
                SetEvent(wake_event);
            }
            contexts_[slot.slot_id] = std::move(ctx);
        }
    }
    if (raced_reset) {
        std::atomic_ref<uint32_t>(hdr->host_error).store(32u, std::memory_order_release);
        std::atomic_ref<uint32_t>(hdr->state).store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
        CloseHandle(wake_event);
        (void)aperture_.free_slot(slot.slot_id);
        quota_.release(principal);
        rsp.status = 11u; // EAGAIN (GPU worker crashed mid-CREATE_CTX)
        push_ctrl_response(rsp);
        return;
    }
    active_ctx_count_.fetch_add(1u, std::memory_order_release);

    rsp.status = 0u;
    rsp.ctx_id = slot.slot_id;
    rsp.slot_gpa = slot.gpa;
    rsp.slot_size = slot.size;
    push_ctrl_response(rsp);
}

void QivAsgDevice::destroy_context_locked(uint32_t ctx_id) {
    std::unique_ptr<ActiveContext> ctx;
    {
        std::lock_guard lock(contexts_mutex_);
        if (ctx_id >= QIV_ASG_MAX_CONTEXTS || !contexts_[ctx_id]) {
            return;
        }
        contexts_[ctx_id]->stop_flag.store(true, std::memory_order_release);
        if (contexts_[ctx_id]->wake_event != nullptr) {
            SetEvent(contexts_[ctx_id]->wake_event);
        }
        ctx = std::move(contexts_[ctx_id]);
    }

    if (ctx->external && external_worker_ != nullptr) {
        external_worker_->on_close_ctx(ctx_id);
    } else if (ctx->worker.joinable()) {
        ctx->worker.join();
    }
    if (ctx->wake_event != nullptr) {
        CloseHandle(ctx->wake_event);
        ctx->wake_event = nullptr;
    }
    const GuestPrincipal principal = ctx->principal;
    ctx.reset();
    (void)aperture_.free_slot(ctx_id);
    quota_.release(principal);
    active_ctx_count_.fetch_sub(1u, std::memory_order_release);
}

void QivAsgDevice::handle_abort_create(const QivAsgCtrlReq& req) {
    QivAsgCtrlRsp rsp{};
    rsp.opcode = QIV_ASG_CTRL_ABORT_CREATE;
    rsp.req_id = req.req_id;

    std::optional<uint32_t> target_ctx_id;
    {
        std::lock_guard lock(contexts_mutex_);
        for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
            if (contexts_[i] && contexts_[i]->create_req_id == req.arg0) {
                target_ctx_id = i;
                break;
            }
        }
    }
    if (target_ctx_id.has_value()) {
        rsp.ctx_id = *target_ctx_id;
        destroy_context_locked(*target_ctx_id);
    }

    rsp.status = 0u;
    push_ctrl_response(rsp);
}

void QivAsgDevice::handle_destroy_ctx(const QivAsgCtrlReq& req) {
    QivAsgCtrlRsp rsp{};
    rsp.opcode = QIV_ASG_CTRL_DESTROY_CTX;
    rsp.req_id = req.req_id;
    rsp.ctx_id = req.ctx_id;

    bool exists = false;
    {
        std::lock_guard lock(contexts_mutex_);
        exists = (req.ctx_id < QIV_ASG_MAX_CONTEXTS && contexts_[req.ctx_id] != nullptr);
    }
    if (!exists) {
        rsp.status = 2u; // ENOENT
        push_ctrl_response(rsp);
        return;
    }

    destroy_context_locked(req.ctx_id);
    rsp.status = 0u;
    push_ctrl_response(rsp);
}

void QivAsgDevice::handle_query_memtrack(const QivAsgCtrlReq& req) {
    QivAsgCtrlRsp rsp{};
    rsp.opcode = QIV_ASG_CTRL_QUERY_MEMTRACK;
    rsp.req_id = req.req_id;

    if (req.arg0 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        rsp.status = 22u; // EINVAL
        push_ctrl_response(rsp);
        return;
    }

    const uint32_t uid = static_cast<uint32_t>(req.arg0);
    uint64_t gl_bytes = 0ULL;
    uint64_t gfx_bytes = 0ULL;
    bool ok = true;

    if (external_worker_ != nullptr) {
        ok = external_worker_->on_query_memtrack(uid, gl_bytes, gfx_bytes);
    } else {
        MemtrackQueryCallback cb;
        {
            std::lock_guard lock(memtrack_cb_mutex_);
            cb = memtrack_query_cb_;
        }
        if (cb) {
            ok = cb(uid, gl_bytes, gfx_bytes);
        }
    }

    rsp.status = ok ? 0u : 11u; // EAGAIN if GPU worker is restarting
    rsp.arg0 = ok ? gl_bytes : 0ULL;
    rsp.arg1 = ok ? gfx_bytes : 0ULL;
    push_ctrl_response(rsp);
}

void QivAsgDevice::handle_ctrl_request(const QivAsgCtrlReq& req) {
    switch (req.opcode) {
        case QIV_ASG_CTRL_CREATE_CTX:
            handle_create_ctx(req);
            break;
        case QIV_ASG_CTRL_DESTROY_CTX:
            handle_destroy_ctx(req);
            break;
        case QIV_ASG_CTRL_ABORT_CREATE:
            handle_abort_create(req);
            break;
        case QIV_ASG_CTRL_QUERY_MEMTRACK:
            handle_query_memtrack(req);
            break;
        default: {
            QivAsgCtrlRsp rsp{};
            rsp.opcode = req.opcode;
            rsp.req_id = req.req_id;
            rsp.ctx_id = req.ctx_id;
            rsp.status = 38u; // ENOSYS
            push_ctrl_response(rsp);
            break;
        }
    }
}

void QivAsgDevice::wake_notified_contexts() {
    for (uint32_t w = 0; w < 2u; ++w) {
        uint64_t bits = std::atomic_ref<uint64_t>(ctrl_->notify_bitmap[w])
                            .exchange(0ULL, std::memory_order_acq_rel);
        while (bits != 0ULL) {
            const uint32_t bit_idx = static_cast<uint32_t>(std::countr_zero(bits));
            bits &= (bits - 1ULL);
            const uint32_t ctx_id = w * 64u + bit_idx;
            std::lock_guard lock(contexts_mutex_);
            if (ctx_id < QIV_ASG_MAX_CONTEXTS && contexts_[ctx_id] &&
                contexts_[ctx_id]->wake_event != nullptr) {
                SetEvent(contexts_[ctx_id]->wake_event);
            }
        }
    }
}

void QivAsgDevice::dispatcher_loop() {
    HANDLE wait_handles[2] = {bus_alloc_.doorbell_event, stop_event_};

    while (!stop_flag_.load(std::memory_order_acquire)) {
        bool did_work = false;

        // 1. Drain any pending control requests (CREATE_CTX / DESTROY_CTX).
        while (!stop_flag_.load(std::memory_order_acquire) &&
               ctrl_req_ring_->readable_bytes() >= sizeof(QivAsgCtrlReq)) {
            QivAsgCtrlReq req{};
            if (ctrl_req_ring_->pop(std::as_writable_bytes(std::span<QivAsgCtrlReq, 1>(&req, 1))) == sizeof(req)) {
                handle_ctrl_request(req);
                did_work = true;
            }
        }
        if (stop_flag_.load(std::memory_order_acquire)) {
            break;
        }

        // 2. Dispatch per-context guest wakeups.
        const uint64_t b0 = std::atomic_ref<uint64_t>(ctrl_->notify_bitmap[0])
                                .load(std::memory_order_acquire);
        const uint64_t b1 = std::atomic_ref<uint64_t>(ctrl_->notify_bitmap[1])
                                .load(std::memory_order_acquire);
        if (b0 != 0ULL || b1 != 0ULL) {
            wake_notified_contexts();
            did_work = true;
        }

        if (did_work) {
            continue;
        }

        // Dekker sleep protocol: publish host_sleeping=1 + full fence before re-checking work.
        ctrl_req_ring_->set_host_sleeping(true);
        const bool has_ctrl = (ctrl_req_ring_->readable_bytes() >= sizeof(QivAsgCtrlReq));
        const bool has_notify =
            (std::atomic_ref<uint64_t>(ctrl_->notify_bitmap[0]).load(std::memory_order_acquire) != 0ULL) ||
            (std::atomic_ref<uint64_t>(ctrl_->notify_bitmap[1]).load(std::memory_order_acquire) != 0ULL);

        if (!has_ctrl && !has_notify && !stop_flag_.load(std::memory_order_acquire)) {
            (void)WaitForMultipleObjects(2u, wait_handles, FALSE, INFINITE);
        }
        ctrl_req_ring_->set_host_sleeping(false);
    }
}

std::optional<std::string> check_asg_guest_abi_ready(
    bool asg_guest_ready,
    bool peer_guest_driver_ready,
    double boot_elapsed_sec) {
    if (asg_guest_ready) {
        return std::nullopt;
    }
    constexpr double kPeerReadyGraceSec = 5.0;
    constexpr double kHardWaitSec = 15.0;
    if ((peer_guest_driver_ready && boot_elapsed_sec >= kPeerReadyGraceSec) ||
        boot_elapsed_sec >= kHardWaitSec) {
        return "Guest image ABI mismatch: /dev/qiv_asg driver did not register "
               "(host expects QIV_ASG_VERSION=" +
               std::to_string(QIV_ASG_VERSION) +
               "). Rebuild or update the guest kernel and Android image.";
    }
    return std::nullopt;
}

} // namespace qiv::devices
