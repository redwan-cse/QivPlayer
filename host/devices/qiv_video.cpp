// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_video.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace qiv::devices {

QivVideoDispatcher::QivVideoDispatcher(
    IVideoCodecBackend* backend,
    QivVideoMemoryOps mem_ops)
    : backend_(backend), mem_ops_(std::move(mem_ops)) {}

uint32_t QivVideoDispatcher::supported_codecs_mask() const noexcept {
    return (backend_ != nullptr) ? backend_->supported_codecs_mask() : 0u;
}

uint32_t QivVideoDispatcher::live_sessions() const noexcept {
    return live_sessions_.load(std::memory_order_acquire);
}

uint32_t QivVideoDispatcher::live_surfaces() const noexcept {
    return (backend_ != nullptr) ? backend_->live_surfaces() : 0u;
}

bool QivVideoDispatcher::read_sg_payload(
    std::span<const uint64_t> validated_pages,
    uint32_t byte_len,
    std::vector<uint8_t>& out_buf) {
    out_buf.clear();
    if (byte_len == 0u) {
        return true;
    }
    if (!mem_ops_.read_gpa) {
        return false;
    }
    const uint32_t needed_pages = static_cast<uint32_t>((static_cast<uint64_t>(byte_len) + 4095ULL) / 4096ULL);
    if (needed_pages > validated_pages.size()) {
        return false;
    }
    out_buf.resize(byte_len);
    uint32_t offset = 0u;
    for (uint32_t i = 0u; i < needed_pages && offset < byte_len; ++i) {
        const uint32_t chunk = std::min<uint32_t>(4096u, byte_len - offset);
        auto dst = std::as_writable_bytes(std::span<uint8_t>(out_buf.data() + offset, chunk));
        if (!mem_ops_.read_gpa(validated_pages[i], dst)) {
            out_buf.clear();
            return false;
        }
        offset += chunk;
    }
    return true;
}

bool QivVideoDispatcher::write_sg_payload(
    std::span<const uint64_t> validated_pages,
    std::span<const uint8_t> data) noexcept {
    if (data.empty()) {
        return true;
    }
    if (!mem_ops_.write_gpa) {
        return false;
    }
    const uint32_t needed_pages = static_cast<uint32_t>((data.size() + 4095ULL) / 4096ULL);
    if (needed_pages > validated_pages.size()) {
        return false;
    }
    size_t offset = 0u;
    for (uint32_t i = 0u; i < needed_pages && offset < data.size(); ++i) {
        const size_t chunk = std::min<size_t>(4096u, data.size() - offset);
        auto src = std::as_bytes(data.subspan(offset, chunk));
        if (!mem_ops_.write_gpa(validated_pages[i], src)) {
            return false;
        }
        offset += chunk;
    }
    return true;
}

QivVideoRsp QivVideoDispatcher::handle_request(const QivVideoReq& req) {
    QivVideoRsp rsp{};
    rsp.req_id = req.req_id;
    rsp.session_id = req.session_id;

    if (backend_ == nullptr) {
        note_rejection();
        rsp.status = QIV_VIDEO_STATUS_ENODEV;
        return rsp;
    }

    if (req.opcode == QIV_VIDEO_OP_CREATE_SESSION) {
        const int32_t vrc = qiv::video::validate_create_req(req, backend_->supported_codecs_mask());
        if (vrc != QIV_VIDEO_STATUS_OK) {
            note_rejection();
            rsp.status = vrc;
            return rsp;
        }

        const bool is_enc = qiv::video::is_encoder_codec(req.codec_id);
        uint32_t new_sid = 0u;
        {
            std::lock_guard lock(mutex_);
            if (!quota_.try_acquire(req.caller_uid, req.on_behalf_uid, is_enc)) {
                note_rejection();
                rsp.status = QIV_VIDEO_STATUS_ENOSPC;
                return rsp;
            }
            for (uint32_t tries = 0u; tries < 64u; ++tries) {
                const uint32_t cand = next_session_id_++;
                if (next_session_id_ == 0u) {
                    next_session_id_ = 1u;
                }
                if (cand != 0u && !sessions_.contains(cand)) {
                    new_sid = cand;
                    break;
                }
            }
            if (new_sid == 0u) {
                quota_.release(req.caller_uid, req.on_behalf_uid, is_enc);
                note_rejection();
                rsp.status = QIV_VIDEO_STATUS_ENOSPC;
                return rsp;
            }
        }

        VideoCreateParams params{};
        params.codec_id = req.codec_id;
        params.width = req.width;
        params.height = req.height;
        params.bitrate_bps = req.bitrate_bps;
        params.fps = req.fps;
        params.intra_period = req.intra_period;
        params.color_aspect = req.color_aspect;
        params.flags = req.flags;

        const int32_t crc = backend_->create_session(new_sid, params);
        if (crc != QIV_VIDEO_STATUS_OK) {
            std::lock_guard lock(mutex_);
            quota_.release(req.caller_uid, req.on_behalf_uid, is_enc);
            note_rejection();
            rsp.status = crc;
            return rsp;
        }

        {
            std::lock_guard lock(mutex_);
            OwnedSession owned{};
            owned.codec_id = req.codec_id;
            owned.owner_uid = req.caller_uid;
            owned.owner_tgid = req.caller_tgid;
            owned.on_behalf_uid = req.on_behalf_uid;
            owned.is_encoder = is_enc;
            sessions_.emplace(new_sid, owned);
            live_sessions_.store(static_cast<uint32_t>(sessions_.size()), std::memory_order_release);
        }

        rsp.status = QIV_VIDEO_STATUS_OK;
        rsp.session_id = new_sid;
        return rsp;
    }

    if (req.opcode == QIV_VIDEO_OP_DESTROY_SESSION) {
        OwnedSession owned{};
        bool found = false;
        {
            std::lock_guard lock(mutex_);
            const auto it = sessions_.find(req.session_id);
            if (it != sessions_.end()) {
                if (it->second.owner_uid != req.caller_uid || it->second.owner_tgid != req.caller_tgid) {
                    note_rejection();
                    rsp.status = QIV_VIDEO_STATUS_EACCES;
                    return rsp;
                }
                owned = it->second;
                sessions_.erase(it);
                quota_.release(owned.owner_uid, owned.on_behalf_uid, owned.is_encoder);
                live_sessions_.store(static_cast<uint32_t>(sessions_.size()), std::memory_order_release);
                found = true;
            }
        }
        if (!found) {
            rsp.status = QIV_VIDEO_STATUS_ENOENT;
            return rsp;
        }
        backend_->destroy_session(req.session_id);
        rsp.status = QIV_VIDEO_STATUS_OK;
        return rsp;
    }

    const int32_t vrc = qiv::video::validate_submit_req(req);
    if (vrc != QIV_VIDEO_STATUS_OK) {
        note_rejection();
        rsp.status = vrc;
        return rsp;
    }

    OwnedSession owned{};
    {
        std::lock_guard lock(mutex_);
        const auto it = sessions_.find(req.session_id);
        if (it == sessions_.end()) {
            note_rejection();
            rsp.status = QIV_VIDEO_STATUS_ENOENT;
            return rsp;
        }
        if (it->second.owner_uid != req.caller_uid || it->second.owner_tgid != req.caller_tgid) {
            note_rejection();
            rsp.status = QIV_VIDEO_STATUS_EACCES;
            return rsp;
        }
        owned = it->second;
    }

    if ((req.opcode == QIV_VIDEO_OP_SUBMIT_DECODE && owned.is_encoder) ||
        (req.opcode == QIV_VIDEO_OP_SUBMIT_ENCODE && !owned.is_encoder)) {
        note_rejection();
        rsp.status = QIV_VIDEO_STATUS_EINVAL;
        return rsp;
    }

    // Snapshot & validate scatter-gather page GPAs into host-local memory ONCE so a compromised
    // guest cannot mutate live shared memory between validation and read/write_gpa (TOCTOU).
    std::vector<uint64_t> validated_sg_pages;
    const uint32_t transfer_bytes = std::max(req.payload_bytes, req.out_capacity_bytes);
    if (transfer_bytes > 0u) {
        if (!mem_ops_.sg_slot_view) {
            note_rejection();
            rsp.status = QIV_VIDEO_STATUS_EIO;
            return rsp;
        }
        const auto live_pages = mem_ops_.sg_slot_view(req.sg_slot, req.sg_page_count);
        if (live_pages.size() != req.sg_page_count || live_pages.size() > QIV_VIDEO_MAX_SG_PAGES) {
            note_rejection();
            rsp.status = QIV_VIDEO_STATUS_EINVAL;
            return rsp;
        }
        validated_sg_pages.assign(live_pages.begin(), live_pages.end());
        const int32_t sg_rc = qiv::video::validate_sg_page_list(validated_sg_pages, transfer_bytes);
        if (sg_rc != QIV_VIDEO_STATUS_OK) {
            note_rejection();
            rsp.status = sg_rc;
            return rsp;
        }
    }

    std::vector<uint8_t> in_buf;
    if (req.payload_bytes > 0u) {
        if (!read_sg_payload(validated_sg_pages, req.payload_bytes, in_buf)) {
            note_rejection();
            rsp.status = QIV_VIDEO_STATUS_EIO;
            return rsp;
        }
    }
    std::vector<uint8_t> out_buf;
    if (req.out_capacity_bytes > 0u) {
        out_buf.resize(req.out_capacity_bytes, 0u);
    }

    VideoSubmitRequest sreq{};
    sreq.opcode = req.opcode;
    sreq.flags = req.flags;
    sreq.color_buffer_id = req.color_buffer_id;
    std::memcpy(sreq.cb_token.data(), req.cb_token, QIV_VIDEO_TOKEN_BYTES);
    sreq.in_bytes = in_buf;
    sreq.out_buffer = out_buf;
    sreq.pts_us = req.pts_us;
    sreq.width = req.width;
    sreq.height = req.height;
    sreq.bitrate_bps = req.bitrate_bps;
    sreq.fps = req.fps;
    sreq.intra_period = req.intra_period;
    sreq.color_aspect = req.color_aspect;

    VideoSubmitResult sres{};
    switch (req.opcode) {
        case QIV_VIDEO_OP_CONFIGURE:
            sres = backend_->configure_session(req.session_id, sreq);
            break;
        case QIV_VIDEO_OP_SUBMIT_DECODE:
            sres = backend_->submit_decode(req.session_id, sreq);
            break;
        case QIV_VIDEO_OP_SUBMIT_ENCODE:
            sres = backend_->submit_encode(req.session_id, sreq);
            break;
        case QIV_VIDEO_OP_FLUSH:
            sres = backend_->flush_session(req.session_id);
            break;
        case QIV_VIDEO_OP_DRAIN:
            sres = backend_->drain_session(req.session_id, sreq);
            break;
        default:
            sres.status = QIV_VIDEO_STATUS_EINVAL;
            break;
    }

    if (sres.status != QIV_VIDEO_STATUS_OK) {
        if (sres.status == QIV_VIDEO_STATUS_EACCES || sres.status == QIV_VIDEO_STATUS_EINVAL) {
            note_rejection();
        }
        rsp.status = sres.status;
        return rsp;
    }

    if (sres.out_bytes > 0u) {
        if (sres.out_bytes > out_buf.size() ||
            !write_sg_payload(validated_sg_pages,
                              std::span<const uint8_t>(out_buf.data(), sres.out_bytes))) {
            rsp.status = QIV_VIDEO_STATUS_EIO;
            return rsp;
        }
    }

    rsp.status = QIV_VIDEO_STATUS_OK;
    rsp.flags = sres.out_flags;
    rsp.out_bytes = sres.out_bytes;
    rsp.coded_width = sres.coded_width;
    rsp.coded_height = sres.coded_height;
    rsp.crop_left = sres.crop_left;
    rsp.crop_top = sres.crop_top;
    rsp.crop_right = sres.crop_right;
    rsp.crop_bottom = sres.crop_bottom;
    rsp.pts_us = sres.pts_us;
    rsp.color_aspect = sres.color_aspect;
    return rsp;
}

void QivVideoDispatcher::destroy_all_sessions() {
    std::array<uint32_t, QIV_VIDEO_MAX_SESSIONS> sids{};
    size_t count = 0u;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [sid, info] : sessions_) {
            if (count < sids.size()) {
                sids[count++] = sid;
            }
        }
        sessions_.clear();
        quota_.clear();
        live_sessions_.store(0u, std::memory_order_release);
    }
    if (backend_ != nullptr) {
        for (size_t i = 0u; i < count; ++i) {
            backend_->destroy_session(sids[i]);
        }
    }
}

QivVideoDevice::~QivVideoDevice() {
    stop();
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::expected<std::unique_ptr<QivVideoDevice>, std::string> QivVideoDevice::create(
    qiv::vmm::QivBus& bus,
    qiv::vmm::SlabAllocator& slabs,
    IVideoCodecBackend* backend) {
    HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_evt == nullptr) {
        return std::unexpected("QivVideoDevice::create: CreateEventW failed");
    }

    auto alloc_res = bus.register_device(
        QIV_DEV_VIDEO, QIV_VIDEO_RING_TOTAL_SIZE, QIV_VIDEO_AUX_SIZE, 0ULL);
    if (!alloc_res.has_value()) {
        CloseHandle(stop_evt);
        return std::unexpected(alloc_res.error());
    }

    const size_t req_ring_bytes = sizeof(QivRingHeader) + QIV_VIDEO_REQ_RING_CAP;
    const size_t rsp_ring_bytes = sizeof(QivRingHeader) + QIV_VIDEO_RSP_RING_CAP;
    if (!qiv::abi::SpscRingView::init(alloc_res->ring_host_ptr + QIV_VIDEO_REQ_RING_OFFSET, req_ring_bytes) ||
        !qiv::abi::SpscRingView::init(alloc_res->ring_host_ptr + QIV_VIDEO_RSP_RING_OFFSET, rsp_ring_bytes)) {
        CloseHandle(stop_evt);
        return std::unexpected("QivVideoDevice::create: failed initializing SPSC rings");
    }

    auto req_view = qiv::abi::SpscRingView::attach(
        alloc_res->ring_host_ptr + QIV_VIDEO_REQ_RING_OFFSET, req_ring_bytes);
    auto rsp_view = qiv::abi::SpscRingView::attach(
        alloc_res->ring_host_ptr + QIV_VIDEO_RSP_RING_OFFSET, rsp_ring_bytes);
    if (!req_view.has_value() || !rsp_view.has_value()) {
        CloseHandle(stop_evt);
        return std::unexpected("QivVideoDevice::create: failed attaching SPSC rings");
    }

    std::memset(alloc_res->aux_host_ptr, 0, QIV_VIDEO_AUX_SIZE);
    auto* ctrl = reinterpret_cast<QivVideoControlPage*>(alloc_res->aux_host_ptr);
    ctrl->caps.magic = QIV_VIDEO_MAGIC;
    ctrl->caps.version = QIV_VIDEO_VERSION;
    ctrl->caps.supported_codecs_mask = (backend != nullptr) ? backend->supported_codecs_mask() : 0u;
    ctrl->caps.max_sessions = QIV_VIDEO_MAX_SESSIONS;
    ctrl->caps.max_width = QIV_VIDEO_MAX_WIDTH;
    ctrl->caps.max_height = QIV_VIDEO_MAX_HEIGHT;
    ctrl->caps.max_compressed_bytes = QIV_VIDEO_MAX_COMPRESSED_BYTES;
    ctrl->caps.max_raw_yuv_bytes = QIV_VIDEO_MAX_RAW_YUV_BYTES;
    ctrl->req_ring_offset = QIV_VIDEO_REQ_RING_OFFSET;
    ctrl->req_ring_size = static_cast<uint32_t>(req_ring_bytes);
    ctrl->rsp_ring_offset = QIV_VIDEO_RSP_RING_OFFSET;
    ctrl->rsp_ring_size = static_cast<uint32_t>(rsp_ring_bytes);
    ctrl->sg_table_offset = QIV_VIDEO_SG_TABLE_OFFSET;
    ctrl->sg_slot_count = QIV_VIDEO_SG_SLOT_COUNT;
    ctrl->sg_slot_size = QIV_VIDEO_SG_SLOT_SIZE;
    ctrl->host_ready = 1u;

    uint8_t* const ring_base = alloc_res->ring_host_ptr;
    QivVideoMemoryOps mem_ops{};
    mem_ops.read_gpa = [&slabs](uint64_t gpa, std::span<std::byte> dst) noexcept -> bool {
        return slabs.read_gpa(gpa, dst);
    };
    mem_ops.write_gpa = [&slabs](uint64_t gpa, std::span<const std::byte> src) noexcept -> bool {
        return slabs.write_gpa(gpa, src);
    };
    mem_ops.sg_slot_view = [ring_base](uint32_t slot, uint32_t page_count) noexcept -> std::span<const uint64_t> {
        if (slot >= QIV_VIDEO_SG_SLOT_COUNT || page_count > QIV_VIDEO_MAX_SG_PAGES) {
            return {};
        }
        const auto* base = reinterpret_cast<const uint64_t*>(
            ring_base + QIV_VIDEO_SG_TABLE_OFFSET + static_cast<size_t>(slot) * QIV_VIDEO_SG_SLOT_SIZE);
        return std::span<const uint64_t>(base, page_count);
    };

    auto dev = std::unique_ptr<QivVideoDevice>(new QivVideoDevice());
    dev->bus_ = &bus;
    dev->alloc_ = *alloc_res;
    dev->ctrl_ = ctrl;
    dev->req_ring_ = *req_view;
    dev->rsp_ring_ = *rsp_view;
    dev->dispatcher_ = std::make_unique<QivVideoDispatcher>(backend, std::move(mem_ops));
    dev->stop_event_ = stop_evt;
    return dev;
}

void QivVideoDevice::start() {
    if (started_) {
        return;
    }
    started_ = true;
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_ = std::thread([this]() { worker_loop(); });
}

void QivVideoDevice::stop() {
    if (!started_) {
        return;
    }
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (dispatcher_) {
        dispatcher_->destroy_all_sessions();
    }
    if (ctrl_ != nullptr) {
        std::atomic_ref<uint32_t>(ctrl_->caps.active_sessions).store(0u, std::memory_order_release);
    }
    started_ = false;
}

uint32_t QivVideoDevice::supported_codecs_mask() const noexcept {
    return dispatcher_ ? dispatcher_->supported_codecs_mask() : 0u;
}

uint32_t QivVideoDevice::live_sessions() const noexcept {
    return dispatcher_ ? dispatcher_->live_sessions() : 0u;
}

uint32_t QivVideoDevice::live_surfaces() const noexcept {
    return dispatcher_ ? dispatcher_->live_surfaces() : 0u;
}

uint64_t QivVideoDevice::rejected_requests() const noexcept {
    return dispatcher_ ? dispatcher_->rejected_requests() : 0ULL;
}

void QivVideoDevice::worker_loop() {
    HANDLE wait_handles[2] = {alloc_.doorbell_event, stop_event_};
    while (!stop_flag_.load(std::memory_order_acquire)) {
        bool processed = false;
        while (!stop_flag_.load(std::memory_order_acquire) &&
               req_ring_->readable_bytes() >= sizeof(QivVideoReq)) {
            QivVideoReq req{};
            if (req_ring_->pop(std::as_writable_bytes(std::span<QivVideoReq, 1>(&req, 1))) != sizeof(req)) {
                break;
            }
            processed = true;
            const QivVideoRsp rsp = dispatcher_->handle_request(req);
            if (ctrl_ != nullptr) {
                std::atomic_ref<uint32_t>(ctrl_->caps.active_sessions)
                    .store(dispatcher_->live_sessions(), std::memory_order_release);
            }

            bool should_ring = false;
            bool pushed = false;
            const auto rsp_bytes = std::as_bytes(std::span<const QivVideoRsp, 1>(&rsp, 1));
            for (uint32_t spin = 0u; spin < 100u && !stop_flag_.load(std::memory_order_acquire); ++spin) {
                if (rsp_ring_->push(rsp_bytes, should_ring)) {
                    pushed = true;
                    break;
                }
                Sleep(1u);
            }
            if (pushed) {
                if (ctrl_ != nullptr) {
                    std::atomic_ref<uint32_t>(ctrl_->irq_pending).store(1u, std::memory_order_release);
                }
                bus_->raise_device_irq(alloc_.slot);
            } else {
                dropped_responses_.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }

        if (!processed) {
            req_ring_->set_host_sleeping(true);
            if (req_ring_->readable_bytes() >= sizeof(QivVideoReq)) {
                req_ring_->set_host_sleeping(false);
                continue;
            }
            const DWORD w = WaitForMultipleObjects(2u, wait_handles, FALSE, INFINITE);
            req_ring_->set_host_sleeping(false);
            if (w == WAIT_OBJECT_0 + 1u || w == WAIT_FAILED) {
                break;
            }
        }
    }
}

} // namespace qiv::devices
