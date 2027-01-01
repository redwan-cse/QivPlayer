// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_blk.hpp"

#include <winioctl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <span>
#include <vector>

namespace qiv::devices {

QivBlkStatus validate_blk_discard_range(
    uint64_t sector,
    uint32_t length,
    uint64_t capacity_sectors,
    uint32_t max_seg_bytes,
    bool read_only,
    uint64_t& out_offset,
    uint64_t& out_end) noexcept {
    out_offset = 0ULL;
    out_end = 0ULL;
    if (read_only) {
        return QIV_BLK_STATUS_RO;
    }
    if (length == 0u || length > max_seg_bytes || (length % QIV_BLK_SECTOR_SIZE) != 0u) {
        return QIV_BLK_STATUS_INVAL;
    }
    const uint64_t num_sectors = static_cast<uint64_t>(length) / QIV_BLK_SECTOR_SIZE;
    if (sector > capacity_sectors || num_sectors > (capacity_sectors - sector)) {
        return QIV_BLK_STATUS_INVAL;
    }
    if (sector > std::numeric_limits<uint64_t>::max() / QIV_BLK_SECTOR_SIZE) {
        return QIV_BLK_STATUS_INVAL;
    }
    const uint64_t offset = sector * QIV_BLK_SECTOR_SIZE;
    if (offset > std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(length)) {
        return QIV_BLK_STATUS_INVAL;
    }
    out_offset = offset;
    out_end = offset + static_cast<uint64_t>(length);
    return QIV_BLK_STATUS_OK;
}

namespace {

constexpr ULONG_PTR kKeyFileIo = 1;
constexpr ULONG_PTR kKeyDoorbell = 2;
constexpr ULONG_PTR kKeyStop = 3;

struct PendingIo;

struct IoOverlapped : OVERLAPPED {
    PendingIo* owner = nullptr;
};

struct PendingIo {
    IoOverlapped ov{};
    uint64_t req_id = 0;
    uint32_t op = 0;
    uint64_t file_offset = 0;
    uint32_t total_length = 0;
    uint32_t bytes_done = 0;
    size_t seg_idx = 0;
    std::vector<qiv::vmm::SlabLease> leases;
};

std::string format_win32_err(const char* step, DWORD err) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s failed (Win32 error %lu)", step, static_cast<unsigned long>(err));
    return std::string(buf);
}

} // namespace

QivBlkDevice::~QivBlkDevice() {
    stop();
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (iocp_ != nullptr) {
        CloseHandle(iocp_);
        iocp_ = nullptr;
    }
    file_handle_.reset();
}

std::expected<std::unique_ptr<QivBlkDevice>, std::string> QivBlkDevice::adopt(
    DiskHandle handle,
    bool read_only) {
    if (!handle.valid()) {
        return std::unexpected("QivBlkDevice::adopt: invalid disk handle");
    }

    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(handle.get(), &file_size) ||
        file_size.QuadPart < static_cast<LONGLONG>(QIV_BLK_SECTOR_SIZE)) {
        return std::unexpected("QivBlkDevice::adopt: backing image must be >= 512 bytes");
    }

    // Enable NTFS sparse attribute on RW disks BEFORE binding to IOCP so FSCTL_SET_ZERO_DATA
    // can deallocate host clusters on guest TRIM/DISCARD (Review Focus #5).
    bool discard_supported = false;
    if (!read_only) {
        BY_HANDLE_FILE_INFORMATION finfo{};
        bool already_sparse =
            (GetFileInformationByHandle(handle.get(), &finfo) != FALSE) &&
            ((finfo.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0u);
        if (!already_sparse) {
            HANDLE sp_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (sp_evt != nullptr) {
                OVERLAPPED ov{};
                ov.hEvent = sp_evt;
                DWORD bytes = 0u;
                BOOL ok = DeviceIoControl(
                    handle.get(), FSCTL_SET_SPARSE, nullptr, 0u, nullptr, 0u, &bytes, &ov);
                if (!ok && GetLastError() == ERROR_IO_PENDING) {
                    ok = GetOverlappedResult(handle.get(), &ov, &bytes, TRUE);
                }
                CloseHandle(sp_evt);
                if (ok && GetFileInformationByHandle(handle.get(), &finfo) != FALSE) {
                    already_sparse = ((finfo.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0u);
                }
            }
        }
        discard_supported = already_sparse;
    }

    HANDLE iocp = CreateIoCompletionPort(handle.get(), nullptr, kKeyFileIo, 1);
    if (iocp == nullptr) {
        return std::unexpected(format_win32_err("CreateIoCompletionPort(qiv_blk)", GetLastError()));
    }

    HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_evt == nullptr) {
        const DWORD err = GetLastError();
        CloseHandle(iocp);
        return std::unexpected(format_win32_err("CreateEventW(qiv_blk stop)", err));
    }

    auto dev = std::unique_ptr<QivBlkDevice>(new QivBlkDevice());
    dev->file_handle_ = std::move(handle);
    dev->iocp_ = iocp;
    dev->stop_event_ = stop_evt;
    dev->capacity_sectors_ = static_cast<uint64_t>(file_size.QuadPart) / QIV_BLK_SECTOR_SIZE;
    dev->read_only_ = read_only;
    dev->discard_enabled_ = discard_supported;
    return dev;
}

std::expected<void, std::string> QivBlkDevice::attach(
    qiv::vmm::QivBus& bus,
    qiv::vmm::SlabAllocator& slabs) {
    if (bus_ != nullptr || slabs_ != nullptr) {
        return std::unexpected("QivBlkDevice::attach: device is already attached");
    }

    const uint64_t features = (read_only_ ? QIV_BLK_FLAG_READONLY : 0ULL) |
                              QIV_BLK_FLAG_FLUSH |
                              (discard_enabled_ ? QIV_BLK_FLAG_DISCARD : 0ULL);
    auto alloc_res = bus.register_device(QIV_DEV_BLK, QIV_BLK_RING_SHMEM_SIZE, 4096ULL, features);
    if (!alloc_res.has_value()) {
        return std::unexpected(alloc_res.error());
    }

    const size_t req_ring_bytes = sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP;
    const size_t rsp_ring_bytes = sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP;
    if (!qiv::abi::SpscRingView::init(alloc_res->ring_host_ptr + QIV_BLK_REQ_RING_OFFSET, req_ring_bytes) ||
        !qiv::abi::SpscRingView::init(alloc_res->ring_host_ptr + QIV_BLK_RSP_RING_OFFSET, rsp_ring_bytes)) {
        return std::unexpected("QivBlkDevice::attach: failed initializing SPSC rings");
    }

    QivBlkConfig cfg{};
    cfg.magic = QIV_BLK_MAGIC;
    cfg.version = QIV_BLK_VERSION;
    cfg.capacity_sectors = capacity_sectors_;
    cfg.sector_size = QIV_BLK_SECTOR_SIZE;
    cfg.flags = static_cast<uint32_t>(features);
    cfg.max_segment_bytes = QIV_BLK_MAX_SEG_BYTES;
    cfg.req_ring_offset = QIV_BLK_REQ_RING_OFFSET;
    cfg.req_ring_size = static_cast<uint32_t>(req_ring_bytes);
    cfg.rsp_ring_offset = QIV_BLK_RSP_RING_OFFSET;
    cfg.rsp_ring_size = static_cast<uint32_t>(rsp_ring_bytes);
    std::memcpy(alloc_res->aux_host_ptr, &cfg, sizeof(cfg));

    bus_ = &bus;
    slabs_ = &slabs;
    alloc_ = *alloc_res;
    return {};
}

std::expected<std::unique_ptr<QivBlkDevice>, std::string> QivBlkDevice::create(
    qiv::vmm::QivBus& bus,
    qiv::vmm::SlabAllocator& slabs,
    const QivBlkConfigOptions& opts) {
    if (opts.image_path.empty()) {
        return std::unexpected("QivBlkDevice::create: empty image_path");
    }

    const DWORD access = opts.read_only ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    const DWORD share = opts.read_only ? (FILE_SHARE_READ | FILE_SHARE_WRITE) : FILE_SHARE_READ;
    DiskHandle fh(CreateFileW(
        opts.image_path.c_str(),
        access,
        share,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
        nullptr));
    if (!fh.valid()) {
        return std::unexpected(format_win32_err("CreateFileW(qiv_blk)", GetLastError()));
    }

    auto dev_res = adopt(std::move(fh), opts.read_only);
    if (!dev_res.has_value()) {
        return std::unexpected(dev_res.error());
    }

    auto attach_res = (*dev_res)->attach(bus, slabs);
    if (!attach_res.has_value()) {
        return std::unexpected(attach_res.error());
    }

    return dev_res;
}

void QivBlkDevice::start() {
    if (started_ || bus_ == nullptr || slabs_ == nullptr) {
        return;
    }
    started_ = true;
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    io_thread_ = std::thread([this]() { io_entry(); });
    doorbell_thread_ = std::thread([this]() { doorbell_loop(); });
}

void QivBlkDevice::stop() {
    if (!started_) {
        return;
    }
    stop_flag_.store(true, std::memory_order_release);
    SetEvent(stop_event_);
    PostQueuedCompletionStatus(iocp_, 0, kKeyStop, nullptr);
    if (doorbell_thread_.joinable()) {
        doorbell_thread_.join();
    }
    if (io_thread_.joinable()) {
        io_thread_.join();
    }
    if (!read_only_ && file_handle_.valid()) {
        (void)FlushFileBuffers(file_handle_.get());
    }
    started_ = false;
}

void QivBlkDevice::doorbell_loop() noexcept {
    HANDLE handles[2] = {stop_event_, alloc_.doorbell_event};
    while (!stop_flag_.load(std::memory_order_acquire)) {
        const DWORD rc = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (rc == WAIT_OBJECT_0 || stop_flag_.load(std::memory_order_acquire)) {
            break;
        }
        if (rc == WAIT_OBJECT_0 + 1) {
            PostQueuedCompletionStatus(iocp_, 0, kKeyDoorbell, nullptr);
        }
    }
}

void QivBlkDevice::fail_device(const char* why) noexcept {
    failed_.store(true, std::memory_order_release);
    std::fputs("[QivBlk] worker stopped on exception (device down until VM restart): ", stderr);
    std::fputs(why != nullptr ? why : "unknown", stderr);
    std::fputs("\n", stderr);
    std::fflush(stderr);
}

#if defined(__clang__)
// Work around LLVM 19 clang-cl Win64 EH + ASan codegen bug where ASan fake-stack / 32-byte
// realignment mismatches MSVC __CxxFrameHandler3 dispCatchObj for catch (const std::exception&).
// Both io_loop() and fail_device() remain fully ASan-instrumented.
__attribute__((no_sanitize("address")))
#endif
void QivBlkDevice::io_entry() noexcept {
    try {
        io_loop();
    } catch (const std::exception& e) {
        fail_device(e.what());
    } catch (...) {
        fail_device("unknown exception");
    }
}

void QivBlkDevice::io_loop() {
    auto req_res = qiv::abi::SpscRingView::attach(
        alloc_.ring_host_ptr + QIV_BLK_REQ_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP);
    auto rsp_res = qiv::abi::SpscRingView::attach(
        alloc_.ring_host_ptr + QIV_BLK_RSP_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP);
    if (!req_res.has_value() || !rsp_res.has_value()) {
        return;
    }
    auto& req_ring = *req_res;
    auto& rsp_ring = *rsp_res;

    struct PendingBarrier {
        uint64_t req_id = 0ULL;
        bool is_discard = false;
        uint64_t file_offset = 0ULL;
        uint64_t beyond_final_zero = 0ULL;
    };

    std::deque<QivBlkCompletion> pending_completions;
    std::deque<PendingBarrier> pending_barriers;
    size_t in_flight = 0;

    // Dedicated event with low bit set on OVERLAPPED::hEvent so synchronous DeviceIoControl
    // (FSCTL_SET_ZERO_DATA) never posts spurious completion packets to the IOCP.
    struct SyncIoctlEventGuard {
        HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~SyncIoctlEventGuard() {
            if (evt != nullptr) {
                CloseHandle(evt);
                evt = nullptr;
            }
        }
    } ioctl_evt_guard;

    // Always cancel and drain ALL in-flight overlapped I/O (including on exception unwind)
    // so every SlabLease is guaranteed released prior to ~SlabAllocator() / VirtualFree.
    struct InFlightIoGuard {
        HANDLE file_handle;
        HANDLE iocp;
        size_t& in_flight_ref;
        qiv::abi::SpscRingView& req_ring_ref;
        ~InFlightIoGuard() {
            if (in_flight_ref > 0) {
                CancelIoEx(file_handle, nullptr);
                while (in_flight_ref > 0) {
                    DWORD bytes = 0;
                    ULONG_PTR key = 0;
                    LPOVERLAPPED ov_ptr = nullptr;
                    if (!GetQueuedCompletionStatus(iocp, &bytes, &key, &ov_ptr, 1000) && ov_ptr == nullptr) {
                        CancelIoEx(file_handle, nullptr);
                        continue;
                    }
                    if (ov_ptr != nullptr && key == kKeyFileIo) {
                        std::unique_ptr<PendingIo> op(static_cast<IoOverlapped*>(ov_ptr)->owner);
                        --in_flight_ref;
                    }
                }
            }
            req_ring_ref.set_host_sleeping(false);
        }
    } io_guard{file_handle_.get(), iocp_, in_flight, req_ring};

    auto flush_completions = [&]() {
        bool pushed_any = false;
        while (!pending_completions.empty()) {
            const auto& c = pending_completions.front();
            bool unused_db = false;
            if (!rsp_ring.push(
                    std::span<const std::byte>(reinterpret_cast<const std::byte*>(&c), sizeof(c)),
                    unused_db)) {
                break;
            }
            pending_completions.pop_front();
            pushed_any = true;
        }
        if (pushed_any) {
            bus_->raise_device_irq(alloc_.slot);
        }
    };

    auto emit_completion = [&](uint64_t req_id, uint32_t status, uint32_t bytes_transferred) {
        QivBlkCompletion c{};
        c.req_id = req_id;
        c.status = status;
        c.bytes_transferred = bytes_transferred;
        pending_completions.push_back(c);
        flush_completions();
    };

    auto run_pending_barriers = [&]() {
        while (in_flight == 0 && !pending_barriers.empty()) {
            const PendingBarrier b = pending_barriers.front();
            pending_barriers.pop_front();
            uint32_t status = QIV_BLK_STATUS_OK;
            if (!b.is_discard) {
                if (!read_only_ && !FlushFileBuffers(file_handle_.get())) {
                    status = QIV_BLK_STATUS_IOERR;
                }
            } else if (read_only_) {
                status = QIV_BLK_STATUS_RO;
            } else if (!discard_enabled_) {
                status = QIV_BLK_STATUS_INVAL;
            } else if (ioctl_evt_guard.evt == nullptr) {
                status = QIV_BLK_STATUS_IOERR;
            } else {
                FILE_ZERO_DATA_INFORMATION fzd{};
                fzd.FileOffset.QuadPart = static_cast<LONGLONG>(b.file_offset);
                fzd.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(b.beyond_final_zero);
                ResetEvent(ioctl_evt_guard.evt);
                OVERLAPPED ov{};
                ov.hEvent = reinterpret_cast<HANDLE>(
                    reinterpret_cast<uintptr_t>(ioctl_evt_guard.evt) | 1ULL);
                DWORD bytes = 0u;
                BOOL ok = DeviceIoControl(
                    file_handle_.get(), FSCTL_SET_ZERO_DATA, &fzd, sizeof(fzd), nullptr, 0u, &bytes, &ov);
                if (!ok && GetLastError() == ERROR_IO_PENDING) {
                    ok = GetOverlappedResult(file_handle_.get(), &ov, &bytes, TRUE);
                }
                if (!ok) {
                    status = QIV_BLK_STATUS_IOERR;
                }
            }
            emit_completion(b.req_id, status, 0u);
        }
    };

    auto issue_segment = [&](std::unique_ptr<PendingIo> op) -> bool {
        const auto& lease = op->leases[op->seg_idx];
        const uint64_t cur_offset = op->file_offset + op->bytes_done;
        op->ov = {};
        op->ov.Offset = static_cast<DWORD>(cur_offset & 0xFFFFFFFFULL);
        op->ov.OffsetHigh = static_cast<DWORD>(cur_offset >> 32);
        op->ov.owner = op.get();

        const DWORD seg_len = static_cast<DWORD>(lease.size());
        BOOL ok = FALSE;
        if (op->op == QIV_BLK_OP_READ) {
            ok = ReadFile(file_handle_.get(), lease.data(), seg_len, nullptr, &op->ov);
        } else {
            ok = WriteFile(file_handle_.get(), lease.data(), seg_len, nullptr, &op->ov);
        }

        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            const uint64_t rid = op->req_id;
            op.reset();
            emit_completion(rid, QIV_BLK_STATUS_IOERR, 0u);
            return false;
        }
        PendingIo* const raw_op = op.release(); // Ownership transferred to IOCP completion packet.
        (void)raw_op;
        ++in_flight;
        return true;
    };

    auto drain_requests = [&]() {
        // Never pop subsequent reads/writes while a FLUSH or DISCARD barrier is waiting for
        // prior in-flight I/O to drain (strict FIFO ordering guarantee!).
        while (pending_completions.empty() && pending_barriers.empty() &&
               req_ring.readable_bytes() >= sizeof(QivBlkRequest)) {
            QivBlkRequest req{};
            const size_t popped = req_ring.pop(
                std::span<std::byte>(reinterpret_cast<std::byte*>(&req), sizeof(req)));
            if (popped != sizeof(req)) {
                break;
            }

            if (req.op == QIV_BLK_OP_FLUSH) {
                pending_barriers.push_back(PendingBarrier{.req_id = req.req_id, .is_discard = false});
                run_pending_barriers();
                continue;
            }

            if (req.op == QIV_BLK_OP_DISCARD) {
                uint64_t off = 0ULL;
                uint64_t end = 0ULL;
                const QivBlkStatus vstatus = validate_blk_discard_range(
                    req.sector, req.length, capacity_sectors_, QIV_BLK_MAX_SEG_BYTES, read_only_, off, end);
                if (vstatus != QIV_BLK_STATUS_OK) {
                    emit_completion(req.req_id, vstatus, 0u);
                    continue;
                }
                if (!discard_enabled_) {
                    emit_completion(req.req_id, QIV_BLK_STATUS_INVAL, 0u);
                    continue;
                }
                pending_barriers.push_back(PendingBarrier{
                    .req_id = req.req_id,
                    .is_discard = true,
                    .file_offset = off,
                    .beyond_final_zero = end,
                });
                run_pending_barriers();
                continue;
            }

            if (req.op != QIV_BLK_OP_READ && req.op != QIV_BLK_OP_WRITE) {
                emit_completion(req.req_id, QIV_BLK_STATUS_INVAL, 0u);
                continue;
            }
            if (req.op == QIV_BLK_OP_WRITE && read_only_) {
                emit_completion(req.req_id, QIV_BLK_STATUS_RO, 0u);
                continue;
            }
            if (req.length == 0 || req.length > QIV_BLK_MAX_SEG_BYTES ||
                (req.length % QIV_BLK_SECTOR_SIZE) != 0u) {
                emit_completion(req.req_id, QIV_BLK_STATUS_INVAL, 0u);
                continue;
            }
            const uint64_t num_sectors = req.length / QIV_BLK_SECTOR_SIZE;
            if (req.sector > capacity_sectors_ || num_sectors > (capacity_sectors_ - req.sector)) {
                emit_completion(req.req_id, QIV_BLK_STATUS_INVAL, 0u);
                continue;
            }

            // Acquire SlabLease(s) covering [guest_gpa, guest_gpa + length), supporting cross-slab spans.
            auto op = std::make_unique<PendingIo>();
            op->req_id = req.req_id;
            op->op = req.op;
            op->file_offset = req.sector * QIV_BLK_SECTOR_SIZE;
            op->total_length = req.length;

            bool lease_ok = true;
            uint32_t remaining = req.length;
            uint64_t cur_gpa = req.guest_gpa;
            while (remaining > 0) {
                const uint64_t slab_rem = QIV_SLAB_SIZE - (cur_gpa % QIV_SLAB_SIZE);
                const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, slab_rem));
                auto lease = slabs_->acquire_gpa_range(cur_gpa, chunk);
                if (!lease.has_value()) {
                    lease_ok = false;
                    break;
                }
                op->leases.push_back(std::move(*lease));
                cur_gpa += chunk;
                remaining -= static_cast<uint32_t>(chunk);
            }

            if (!lease_ok || op->leases.empty()) {
                emit_completion(req.req_id, QIV_BLK_STATUS_IOERR, 0u);
                continue;
            }

            issue_segment(std::move(op));
        }
    };

    while (!stop_flag_.load(std::memory_order_acquire)) {
        req_ring.set_host_sleeping(false);
        run_pending_barriers();
        drain_requests();
        flush_completions();
        run_pending_barriers();

        DWORD wait_ms = INFINITE;
        if (!pending_completions.empty()) {
            wait_ms = 1;
        } else if (in_flight == 0 && pending_barriers.empty()) {
            req_ring.set_host_sleeping(true);
            if (req_ring.readable_bytes() >= sizeof(QivBlkRequest)) {
                req_ring.set_host_sleeping(false);
                continue;
            }
        }

        DWORD bytes_transferred = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED ov_ptr = nullptr;
        const BOOL ok = GetQueuedCompletionStatus(iocp_, &bytes_transferred, &key, &ov_ptr, wait_ms);

        if (key == kKeyStop || stop_flag_.load(std::memory_order_acquire)) {
            if (ov_ptr != nullptr && key == kKeyFileIo) {
                std::unique_ptr<PendingIo> op(static_cast<IoOverlapped*>(ov_ptr)->owner);
                --in_flight;
            }
            break;
        }

        if (ov_ptr != nullptr && key == kKeyFileIo) {
            std::unique_ptr<PendingIo> op(static_cast<IoOverlapped*>(ov_ptr)->owner);
            --in_flight;

            const size_t expected_seg = op->leases[op->seg_idx].size();
            if (ok && bytes_transferred == expected_seg) {
                op->bytes_done += bytes_transferred;
                ++op->seg_idx;
                if (op->seg_idx < op->leases.size()) {
                    issue_segment(std::move(op));
                } else {
                    const uint64_t rid = op->req_id;
                    const uint32_t done = op->bytes_done;
                    op.reset(); // Release all SlabLeases BEFORE notifying guest!
                    emit_completion(rid, QIV_BLK_STATUS_OK, done);
                }
            } else {
                const uint64_t rid = op->req_id;
                op.reset();
                emit_completion(rid, QIV_BLK_STATUS_IOERR, 0u);
            }
        }
    }

    // InFlightIoGuard cancels & drains in-flight overlapped I/O and resets req_ring sleep state.
}

} // namespace qiv::devices
