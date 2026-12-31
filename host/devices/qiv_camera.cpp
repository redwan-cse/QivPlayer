// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_camera.hpp"
#include "devices/media_camera_capture.hpp"
#include "devices/screen_camera_capture.hpp"
#include "devices/webcam_capture.hpp"

#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>

namespace qiv::devices {

namespace {

uint64_t steady_now_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint32_t clamp_even(uint32_t val, uint32_t lo, uint32_t hi) noexcept {
    uint32_t v = std::clamp(val, lo, hi);
    return v & ~1u;
}

} // namespace

QivCameraDevice::~QivCameraDevice() {
    stop();
    if (wake_event_ != nullptr) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::expected<std::unique_ptr<QivCameraDevice>, std::string> QivCameraDevice::create(
    qiv::vmm::QivBus& bus,
    const QivCameraConfig& cfg) {
    auto bus_res = bus.register_device(
        QIV_DEV_CAMERA,
        QIV_CAMERA_RING_TOTAL_SIZE,
        QIV_CAMERA_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivCameraDevice>(new QivCameraDevice());
    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;
    dev->source_id_ = cfg.initial_source.empty() ? "auto_webcam" : cfg.initial_source;
    dev->media_path_ = cfg.initial_media_path;

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dev->wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (dev->stop_event_ == nullptr || dev->wake_event_ == nullptr) {
        return std::unexpected("QivCameraDevice::create: CreateEventW failed");
    }

    std::memset(dev->bus_alloc_.ring_host_ptr, 0, static_cast<size_t>(dev->bus_alloc_.ring_size));
    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_CAMERA_AUX_SIZE);

    dev->ctrl_ = reinterpret_cast<QivCameraControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_CAMERA_MAGIC;
    dev->ctrl_->version = QIV_CAMERA_VERSION;
    dev->ctrl_->num_slots = QIV_CAMERA_NUM_SLOTS;
    dev->ctrl_->slot_size = QIV_CAMERA_SLOT_SIZE;
    dev->ctrl_->stream_state = QIV_CAMERA_STATE_STOPPED;
    dev->ctrl_->status_flags = QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE;
    dev->ctrl_->frame_format = QIV_CAMERA_FMT_NV12;
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);
    return dev;
}

void QivCameraDevice::start() {
    if (worker_thread_.joinable()) {
        return;
    }
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_thread_ = std::thread([this]() { worker_entry(); });
}

void QivCameraDevice::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
    if (bus_alloc_.doorbell_event != nullptr) {
        SetEvent(bus_alloc_.doorbell_event);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    capture_active_.store(false, std::memory_order_release);
}

void QivCameraDevice::set_source(std::string source_id) {
    {
        std::lock_guard lock(state_mu_);
        source_id_ = source_id.empty() ? "auto_webcam" : std::move(source_id);
        ++source_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
}

void QivCameraDevice::set_source(std::string source_id, std::string media_path) {
    {
        std::lock_guard lock(state_mu_);
        source_id_ = source_id.empty() ? "auto_webcam" : std::move(source_id);
        media_path_ = std::move(media_path);
        ++source_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
}

std::string QivCameraDevice::current_source() const {
    std::lock_guard lock(state_mu_);
    return source_id_;
}

std::string QivCameraDevice::current_media_path() const {
    std::lock_guard lock(state_mu_);
    return media_path_;
}

void QivCameraDevice::set_synthetic_test_frame(
    std::span<const uint8_t> nv12_bytes,
    uint32_t width,
    uint32_t height) {
    const size_t expected = static_cast<size_t>(width) * height * 3u / 2u;
    if (width < 2u || height < 2u || (width & 1u) != 0u || (height & 1u) != 0u ||
        width > QIV_CAMERA_MAX_WIDTH || height > QIV_CAMERA_MAX_HEIGHT ||
        nv12_bytes.size() < expected || expected > QIV_CAMERA_SLOT_SIZE) {
        return;
    }
    {
        std::lock_guard lock(state_mu_);
        synthetic_nv12_.assign(nv12_bytes.begin(), nv12_bytes.begin() + static_cast<std::ptrdiff_t>(expected));
        synthetic_w_ = width;
        synthetic_h_ = height;
        ++source_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
}

void QivCameraDevice::clear_synthetic_test_frame() {
    {
        std::lock_guard lock(state_mu_);
        synthetic_nv12_.clear();
        synthetic_w_ = 0u;
        synthetic_h_ = 0u;
        ++source_generation_;
    }
    if (wake_event_ != nullptr) {
        SetEvent(wake_event_);
    }
}

bool QivCameraDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

void QivCameraDevice::set_virtual_scene_fallback() noexcept {
    if (ctrl_ == nullptr) {
        return;
    }
    std::atomic_ref<uint32_t>(ctrl_->status_flags).store(
        QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE, std::memory_order_release);
}

void QivCameraDevice::publish_metadata(
    uint32_t slot,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint64_t timestamp_ns) noexcept {
    std::atomic_ref<uint32_t> seq_ref(ctrl_->frame_seq);
    const uint32_t cur = seq_ref.load(std::memory_order_relaxed);
    const uint32_t odd = (cur & 1u) ? cur : (cur + 1u);
    seq_ref.store(odd, std::memory_order_release);

    std::atomic_ref<uint32_t>(ctrl_->active_slot).store(slot, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl_->frame_width).store(width, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl_->frame_height).store(height, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl_->frame_stride).store(stride, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl_->frame_format).store(QIV_CAMERA_FMT_NV12, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(ctrl_->frame_timestamp_ns).store(timestamp_ns, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl_->status_flags).store(
        QIV_CAMERA_STATUS_FRAME_READY, std::memory_order_release);

    seq_ref.store(odd + 1u, std::memory_order_release);
    frames_published_.fetch_add(1ULL, std::memory_order_acq_rel);
}

void QivCameraDevice::fail_device(const char* why) noexcept {
    capture_active_.store(false, std::memory_order_release);
    set_virtual_scene_fallback();
    failed_.store(true, std::memory_order_release);
    std::fputs("[QivCamera] worker stopped on exception (device down until VM restart): ", stderr);
    std::fputs(why != nullptr ? why : "unknown", stderr);
    std::fputs("\n", stderr);
    std::fflush(stderr);
}

#if defined(__clang__)
// Work around LLVM 19 clang-cl Win64 EH + ASan codegen bug where ASan fake-stack / 32-byte
// realignment mismatches MSVC __CxxFrameHandler3 dispCatchObj for catch (const std::exception&).
// Both worker_loop() and fail_device() remain fully ASan-instrumented.
__attribute__((no_sanitize("address")))
#endif
void QivCameraDevice::worker_entry() noexcept {
    try {
        worker_loop();
    } catch (const std::exception& e) {
        fail_device(e.what());
    } catch (...) {
        fail_device("unknown exception");
    }
}

void QivCameraDevice::worker_loop() {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_init = SUCCEEDED(com_hr);
    struct CoUninitGuard {
        bool init = false;
        ~CoUninitGuard() {
            if (init) {
                CoUninitialize();
            }
        }
    } com_guard{com_init};

    WebcamCaptureSession webcam;
    ScreenCameraCaptureSession screen;
    ImageCameraCaptureSession image_file;
    VideoCameraCaptureSession video_file;
    uint64_t active_gen = 0ULL;
    uint64_t failed_media_gen = 0ULL;

    auto close_all_sessions = [&]() noexcept {
        webcam.close();
        screen.close();
        image_file.close();
        video_file.close();
        capture_active_.store(false, std::memory_order_release);
    };

    auto wait_interruptible = [&](DWORD timeout_ms) noexcept -> bool {
        HANDLE waits[3] = {stop_event_, wake_event_, bus_alloc_.doorbell_event};
        const DWORD count = (bus_alloc_.doorbell_event != nullptr) ? 3u : 2u;
        const DWORD wr = WaitForMultipleObjects(count, waits, FALSE, timeout_ms);
        return wr != WAIT_OBJECT_0;
    };

    while (!stop_flag_.load(std::memory_order_acquire)) {
        const uint32_t state =
            std::atomic_ref<uint32_t>(ctrl_->stream_state).load(std::memory_order_acquire);
        if (state != QIV_CAMERA_STATE_RUNNING) {
            failed_media_gen = 0ULL;
            close_all_sessions();
            set_virtual_scene_fallback();
            if (!wait_interruptible(INFINITE)) {
                break;
            }
            continue;
        }

        std::string source;
        std::string media_path;
        uint64_t gen = 0ULL;
        std::vector<uint8_t> synth;
        uint32_t synth_w = 0u;
        uint32_t synth_h = 0u;
        {
            std::lock_guard lock(state_mu_);
            source = source_id_;
            media_path = media_path_;
            gen = source_generation_;
            if (!synthetic_nv12_.empty()) {
                synth = synthetic_nv12_;
                synth_w = synthetic_w_;
                synth_h = synthetic_h_;
            }
        }

        if (gen != active_gen) {
            close_all_sessions();
            active_gen = gen;
            failed_media_gen = 0ULL;
        }

        // 1. Deterministic synthetic test frame takes priority for automated HW verification.
        if (!synth.empty()) {
            const uint32_t slot = next_slot_;
            next_slot_ = (next_slot_ + 1u) % QIV_CAMERA_NUM_SLOTS;
            uint8_t* slot_ptr =
                bus_alloc_.ring_host_ptr + static_cast<size_t>(slot) * QIV_CAMERA_SLOT_SIZE;
            std::memcpy(slot_ptr, synth.data(), synth.size());
            publish_metadata(slot, synth_w, synth_h, synth_w, steady_now_ns());
            capture_active_.store(true, std::memory_order_release);
            if (!wait_interruptible(33u)) {
                break;
            }
            continue;
        }

        // 2. Explicit AOSP Virtual Scene mode (0% host capture CPU).
        if (source == "virtual") {
            close_all_sessions();
            set_virtual_scene_fallback();
            if (!wait_interruptible(INFINITE)) {
                break;
            }
            continue;
        }

        const uint32_t req_w = clamp_even(
            std::atomic_ref<uint32_t>(ctrl_->req_width).load(std::memory_order_relaxed),
            160u, QIV_CAMERA_MAX_WIDTH);
        const uint32_t req_h = clamp_even(
            std::atomic_ref<uint32_t>(ctrl_->req_height).load(std::memory_order_relaxed),
            120u, QIV_CAMERA_MAX_HEIGHT);
        const uint32_t req_fps = std::clamp(
            std::atomic_ref<uint32_t>(ctrl_->req_fps).load(std::memory_order_relaxed),
            5u, 60u);
        const DWORD frame_ms = std::max<DWORD>(16u, static_cast<DWORD>(1000u / req_fps));

        // 3. Static Image / QR Code Virtual Camera mode.
        if (source == "image_file") {
            webcam.close();
            screen.close();
            video_file.close();
            if (failed_media_gen == active_gen) {
                capture_active_.store(false, std::memory_order_release);
                set_virtual_scene_fallback();
                if (!wait_interruptible(INFINITE)) {
                    break;
                }
                continue;
            }
            if (!image_file.is_open()) {
                media_open_attempts_.fetch_add(1ULL, std::memory_order_release);
                if (!image_file.open(media_path, req_w, req_h)) {
                    failed_media_gen = active_gen;
                    capture_active_.store(false, std::memory_order_release);
                    set_virtual_scene_fallback();
                    if (!wait_interruptible(INFINITE)) {
                        break;
                    }
                    continue;
                }
            }
            const uint32_t slot = next_slot_;
            uint8_t* slot_ptr =
                bus_alloc_.ring_host_ptr + static_cast<size_t>(slot) * QIV_CAMERA_SLOT_SIZE;
            uint32_t out_w = 0u;
            uint32_t out_h = 0u;
            if (image_file.copy_frame_nv12(slot_ptr, QIV_CAMERA_SLOT_SIZE, out_w, out_h)) {
                next_slot_ = (next_slot_ + 1u) % QIV_CAMERA_NUM_SLOTS;
                publish_metadata(slot, out_w, out_h, out_w, steady_now_ns());
                capture_active_.store(true, std::memory_order_release);
            } else {
                capture_active_.store(false, std::memory_order_release);
                set_virtual_scene_fallback();
            }
            if (!wait_interruptible(66u)) {
                break;
            }
            continue;
        }

        // 4. Looping MP4 Video File Virtual Camera mode.
        if (source == "video_file") {
            webcam.close();
            screen.close();
            image_file.close();
            if (failed_media_gen == active_gen) {
                capture_active_.store(false, std::memory_order_release);
                set_virtual_scene_fallback();
                if (!wait_interruptible(INFINITE)) {
                    break;
                }
                continue;
            }
            if (!video_file.is_open()) {
                media_open_attempts_.fetch_add(1ULL, std::memory_order_release);
                if (!video_file.open(media_path, req_w, req_h)) {
                    failed_media_gen = active_gen;
                    capture_active_.store(false, std::memory_order_release);
                    set_virtual_scene_fallback();
                    if (!wait_interruptible(INFINITE)) {
                        break;
                    }
                    continue;
                }
            }
            const uint32_t slot = next_slot_;
            uint8_t* slot_ptr =
                bus_alloc_.ring_host_ptr + static_cast<size_t>(slot) * QIV_CAMERA_SLOT_SIZE;
            uint32_t out_w = 0u;
            uint32_t out_h = 0u;
            uint32_t vid_frame_ms = frame_ms;
            bool fatal_err = false;
            if (video_file.read_next_frame_nv12(
                    slot_ptr, QIV_CAMERA_SLOT_SIZE, out_w, out_h, vid_frame_ms, fatal_err)) {
                next_slot_ = (next_slot_ + 1u) % QIV_CAMERA_NUM_SLOTS;
                publish_metadata(slot, out_w, out_h, out_w, steady_now_ns());
                capture_active_.store(true, std::memory_order_release);
                if (!wait_interruptible(std::max<DWORD>(16u, static_cast<DWORD>(vid_frame_ms)))) {
                    break;
                }
            } else if (fatal_err) {
                video_file.close();
                failed_media_gen = active_gen;
                capture_active_.store(false, std::memory_order_release);
                set_virtual_scene_fallback();
                if (!wait_interruptible(INFINITE)) {
                    break;
                }
            } else {
                if (!wait_interruptible(10u)) {
                    break;
                }
            }
            continue;
        }

        // 5. Draggable Screen-Region Virtual Camera mode.
        if (source == "screen_region") {
            webcam.close();
            image_file.close();
            video_file.close();
            if (!screen.is_open()) {
                if (!screen.open(req_w, req_h)) {
                    capture_active_.store(false, std::memory_order_release);
                    set_virtual_scene_fallback();
                    if (!wait_interruptible(500u)) {
                        break;
                    }
                    continue;
                }
            }
            const uint32_t slot = next_slot_;
            uint8_t* slot_ptr =
                bus_alloc_.ring_host_ptr + static_cast<size_t>(slot) * QIV_CAMERA_SLOT_SIZE;
            if (screen.capture_frame_nv12(slot_ptr, QIV_CAMERA_SLOT_SIZE, req_w, req_h, req_w)) {
                next_slot_ = (next_slot_ + 1u) % QIV_CAMERA_NUM_SLOTS;
                publish_metadata(slot, req_w, req_h, req_w, steady_now_ns());
                capture_active_.store(true, std::memory_order_release);
            } else {
                capture_active_.store(false, std::memory_order_release);
                set_virtual_scene_fallback();
            }
            if (!wait_interruptible(frame_ms)) {
                break;
            }
            continue;
        }

        // 6. Physical Windows Media Foundation webcam ("auto_webcam" or "webcam:<id>").
        screen.close();
        image_file.close();
        video_file.close();
        std::string_view preferred_id{};
        if (source.starts_with("webcam:")) {
            preferred_id = std::string_view(source).substr(7u);
        }

        if (!webcam.is_open()) {
            if (!webcam.open(preferred_id, req_w, req_h)) {
                capture_active_.store(false, std::memory_order_release);
                set_virtual_scene_fallback();
                if (!wait_interruptible(1000u)) {
                    break;
                }
                continue;
            }
            capture_active_.store(true, std::memory_order_release);
        }

        const uint32_t slot = next_slot_;
        uint8_t* slot_ptr =
            bus_alloc_.ring_host_ptr + static_cast<size_t>(slot) * QIV_CAMERA_SLOT_SIZE;
        bool fatal_err = false;
        if (webcam.read_frame_nv12(slot_ptr, QIV_CAMERA_SLOT_SIZE, req_w, req_h, req_w, fatal_err)) {
            next_slot_ = (next_slot_ + 1u) % QIV_CAMERA_NUM_SLOTS;
            publish_metadata(slot, req_w, req_h, req_w, steady_now_ns());
            capture_active_.store(true, std::memory_order_release);
            if (!wait_interruptible(5u)) {
                break;
            }
        } else if (fatal_err) {
            webcam.close();
            capture_active_.store(false, std::memory_order_release);
            set_virtual_scene_fallback();
            if (!wait_interruptible(1000u)) {
                break;
            }
        } else {
            if (!wait_interruptible(10u)) {
                break;
            }
        }
    }

    close_all_sessions();
    set_virtual_scene_fallback();
}

} // namespace qiv::devices
