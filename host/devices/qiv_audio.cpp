// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_audio.hpp"

#include <Audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <span>
#include <vector>

namespace qiv::devices {

namespace {

constexpr uint32_t kDefaultPeriodFrames48k = 480u; // 10 ms @ 48 kHz

struct WasapiSession {
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<IMMDevice> device;
    Microsoft::WRL::ComPtr<IAudioClient3> client3;
    Microsoft::WRL::ComPtr<IAudioRenderClient> render_client;
    HANDLE render_event = nullptr;
    HANDLE mmcss_handle = nullptr;
    UINT32 buffer_frames = 0u;
    uint32_t period_frames = kDefaultPeriodFrames48k;
    uint32_t mix_rate = QIV_AUDIO_SAMPLE_RATE;
    uint16_t mix_channels = QIV_AUDIO_CHANNELS;
    uint16_t mix_bits = 32u;
    bool mix_is_float = true;
    bool started = false;

    void shutdown() noexcept {
        if (started && client3) {
            (void)client3->Stop();
            started = false;
        }
        if (mmcss_handle != nullptr) {
            (void)AvRevertMmThreadCharacteristics(mmcss_handle);
            mmcss_handle = nullptr;
        }
        render_client.Reset();
        client3.Reset();
        device.Reset();
        enumerator.Reset();
        if (render_event != nullptr) {
            CloseHandle(render_event);
            render_event = nullptr;
        }
    }

    ~WasapiSession() { shutdown(); }

    bool open(bool prefer_low_latency) noexcept {
        shutdown();
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator));
        if (FAILED(hr) || !enumerator) {
            return false;
        }
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || !device) {
            return false;
        }
        hr = device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client3.GetAddressOf()));
        if (FAILED(hr) || !client3) {
            return false;
        }

        WAVEFORMATEX* mix_fmt = nullptr;
        hr = client3->GetMixFormat(&mix_fmt);
        if (FAILED(hr) || mix_fmt == nullptr) {
            return false;
        }

        mix_rate = mix_fmt->nSamplesPerSec > 0 ? mix_fmt->nSamplesPerSec : QIV_AUDIO_SAMPLE_RATE;
        mix_channels = mix_fmt->nChannels > 0 ? mix_fmt->nChannels : QIV_AUDIO_CHANNELS;
        mix_bits = mix_fmt->wBitsPerSample > 0 ? mix_fmt->wBitsPerSample : 16u;
        mix_is_float = (mix_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
        if (mix_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix_fmt->cbSize >= 22) {
            const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix_fmt);
            mix_is_float = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
        }

        render_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (render_event == nullptr) {
            CoTaskMemFree(mix_fmt);
            return false;
        }

        UINT32 def_p = 0u, fund_p = 0u, min_p = 0u, max_p = 0u;
        bool initialized = false;
        if (is_native_wasapi_mix_format(mix_rate, mix_channels, mix_bits, mix_is_float) &&
            SUCCEEDED(client3->GetSharedModeEnginePeriod(mix_fmt, &def_p, &fund_p, &min_p, &max_p))) {
            const uint32_t chosen = select_audio_period_frames(min_p, def_p, prefer_low_latency);
            hr = client3->InitializeSharedAudioStream(
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK, chosen, mix_fmt, nullptr);
            if (SUCCEEDED(hr)) {
                period_frames = chosen;
                initialized = true;
            }
        }
        if (!initialized) {
            // Request automatic WASAPI sample-rate/bit-depth conversion when endpoint mix format
            // is not 48 kHz float32/int16 (or as automatic 10 ms shared-mode OEM fallback).
            WAVEFORMATEX pcm48{};
            pcm48.wFormatTag = WAVE_FORMAT_PCM;
            pcm48.nChannels = QIV_AUDIO_CHANNELS;
            pcm48.nSamplesPerSec = QIV_AUDIO_SAMPLE_RATE;
            pcm48.wBitsPerSample = 16u;
            pcm48.nBlockAlign = static_cast<WORD>(QIV_AUDIO_CHANNELS * 2u);
            pcm48.nAvgBytesPerSec = QIV_AUDIO_SAMPLE_RATE * pcm48.nBlockAlign;
            constexpr REFERENCE_TIME kTenMs = 100000; // 100ns units
            hr = client3->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                kTenMs,
                0,
                &pcm48,
                nullptr);
            if (SUCCEEDED(hr)) {
                mix_rate = QIV_AUDIO_SAMPLE_RATE;
                mix_channels = QIV_AUDIO_CHANNELS;
                mix_bits = 16u;
                mix_is_float = false;
                period_frames = kDefaultPeriodFrames48k;
            } else {
                hr = client3->Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    kTenMs,
                    0,
                    mix_fmt,
                    nullptr);
                if (FAILED(hr)) {
                    CoTaskMemFree(mix_fmt);
                    shutdown();
                    return false;
                }
                period_frames = kDefaultPeriodFrames48k;
            }
        }
        CoTaskMemFree(mix_fmt);

        if (FAILED(client3->SetEventHandle(render_event)) ||
            FAILED(client3->GetBufferSize(&buffer_frames)) ||
            FAILED(client3->GetService(IID_PPV_ARGS(&render_client))) ||
            !render_client) {
            shutdown();
            return false;
        }

        DWORD task_idx = 0u;
        mmcss_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);
        if (FAILED(client3->Start())) {
            shutdown();
            return false;
        }
        started = true;
        return true;
    }
};

} // namespace

uint32_t select_audio_period_frames(
    uint32_t min_period_frames,
    uint32_t default_period_frames,
    bool prefer_low_latency) noexcept {
    if (prefer_low_latency && min_period_frames > 0u) {
        return min_period_frames;
    }
    if (default_period_frames > 0u) {
        return default_period_frames;
    }
    return kDefaultPeriodFrames48k;
}

WasapiWritePlan plan_wasapi_write(
    uint32_t buffer_frames,
    uint32_t padding_frames,
    uint32_t period_frames,
    uint32_t readable_frames,
    uint32_t max_chunk_frames) noexcept {
    const uint32_t avail = (buffer_frames > padding_frames) ? (buffer_frames - padding_frames) : 0u;
    if (avail == 0u || max_chunk_frames == 0u) {
        return {};
    }
    if (readable_frames > 0u) {
        const uint32_t pcm = std::min({avail, readable_frames, max_chunk_frames});
        return WasapiWritePlan{pcm, 0u};
    }
    const uint32_t low_water = std::max<uint32_t>(1u, period_frames);
    if (padding_frames < low_water) {
        const uint32_t silent = std::min(avail, low_water);
        return WasapiWritePlan{0u, silent};
    }
    return {};
}

bool is_native_wasapi_mix_format(
    uint32_t sample_rate,
    uint16_t channels,
    uint16_t bits_per_sample,
    bool is_float) noexcept {
    if (sample_rate != QIV_AUDIO_SAMPLE_RATE || channels < QIV_AUDIO_CHANNELS) {
        return false;
    }
    if (is_float) {
        return bits_per_sample == 32u;
    }
    return bits_per_sample == 16u;
}

QivAudioDevice::~QivAudioDevice() {
    stop();
    if (stop_event_ != nullptr) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

std::expected<std::unique_ptr<QivAudioDevice>, std::string> QivAudioDevice::create(
    qiv::vmm::QivBus& bus,
    const QivAudioConfig& cfg) {
    auto bus_res = bus.register_device(
        QIV_DEV_AUDIO,
        QIV_AUDIO_RING_TOTAL_SIZE,
        QIV_AUDIO_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivAudioDevice>(new QivAudioDevice());
    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;
    dev->cfg_ = cfg;
    dev->muted_.store(cfg.initial_muted || !cfg.enable_wasapi, std::memory_order_release);

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (dev->stop_event_ == nullptr) {
        return std::unexpected("QivAudioDevice::create: CreateEventW(stop_event) failed");
    }

    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_AUDIO_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_AUDIO_G2H_OFFSET, kRingBytes)) {
        return std::unexpected("QivAudioDevice::create: failed initializing audio SPSC ring");
    }
    auto g2h = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_AUDIO_G2H_OFFSET, kRingBytes);
    if (!g2h.has_value()) {
        return std::unexpected("QivAudioDevice::create: failed attaching audio SPSC ring");
    }
    dev->g2h_ring_.emplace(*g2h);

    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_AUDIO_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivAudioControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_AUDIO_MAGIC;
    dev->ctrl_->version = QIV_AUDIO_VERSION;
    dev->ctrl_->g2h_ring_offset = QIV_AUDIO_G2H_OFFSET;
    dev->ctrl_->g2h_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->sample_rate = QIV_AUDIO_SAMPLE_RATE;
    dev->ctrl_->channels = QIV_AUDIO_CHANNELS;
    dev->ctrl_->format = QIV_AUDIO_FMT_S16_LE;
    dev->ctrl_->period_frames = kDefaultPeriodFrames48k;
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);

    return dev;
}

void QivAudioDevice::start() {
    if (worker_thread_.joinable()) {
        return;
    }
    stop_flag_.store(false, std::memory_order_release);
    ResetEvent(stop_event_);
    worker_thread_ = std::thread([this]() { worker_entry(); });
}

void QivAudioDevice::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
}

void QivAudioDevice::set_muted(bool muted) noexcept {
    muted_.store(muted, std::memory_order_release);
    if (bus_alloc_.doorbell_event != nullptr) {
        SetEvent(bus_alloc_.doorbell_event);
    }
}

bool QivAudioDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

void QivAudioDevice::drain_silent_chunk() noexcept {
    if (!g2h_ring_.has_value()) {
        return;
    }
    std::array<std::byte, 4096> scratch{};
    for (;;) {
        const size_t n = g2h_ring_->pop(scratch);
        if (n == 0u) {
            break;
        }
        const uint64_t frames = n / QIV_AUDIO_BYTES_PER_FRAME;
        if (frames > 0u) {
            const uint64_t total = frames_played_.fetch_add(frames, std::memory_order_acq_rel) + frames;
            std::atomic_ref<uint64_t>(ctrl_->frames_played).store(total, std::memory_order_release);
        }
    }
}

void QivAudioDevice::fail_device(const char* why) noexcept {
    failed_.store(true, std::memory_order_release);
    using_silent_sink_.store(true, std::memory_order_release);
    if (g2h_ring_.has_value()) {
        g2h_ring_->set_host_sleeping(false);
    }
    std::fputs("[QivAudio] worker stopped on exception (device down until VM restart): ", stderr);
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
void QivAudioDevice::worker_entry() noexcept {
    try {
        worker_loop();
    } catch (const std::exception& e) {
        fail_device(e.what());
    } catch (...) {
        fail_device("unknown exception");
    }
}

void QivAudioDevice::worker_loop() {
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
    WasapiSession wasapi{};
    struct WasapiGuard {
        WasapiSession& s;
        ~WasapiGuard() { s.shutdown(); }
    } wasapi_guard{wasapi};
    std::vector<int16_t> pcm_buf(4096u * QIV_AUDIO_CHANNELS);

    while (!stop_flag_.load(std::memory_order_acquire)) {
        const uint32_t state = std::atomic_ref<uint32_t>(ctrl_->stream_state).load(std::memory_order_acquire);
        const uint32_t readable_frames =
            static_cast<uint32_t>(g2h_ring_->readable_bytes() / QIV_AUDIO_BYTES_PER_FRAME);

        if (state == QIV_AUDIO_STATE_STOPPED && readable_frames == 0u) {
            if (wasapi.started) {
                // Allow buffered tail samples to play out cleanly before closing WASAPI.
                for (int drain_iter = 0; drain_iter < 10 && !stop_flag_.load(std::memory_order_acquire); ++drain_iter) {
                    UINT32 tail_pad = 0u;
                    if (FAILED(wasapi.client3->GetCurrentPadding(&tail_pad)) || tail_pad == 0u) {
                        break;
                    }
                    HANDLE drain_waits[2] = {stop_event_, wasapi.render_event};
                    if (WaitForMultipleObjects(2u, drain_waits, FALSE, 15u) == WAIT_OBJECT_0) {
                        break;
                    }
                }
                wasapi.shutdown();
            }
            using_silent_sink_.store(true, std::memory_order_release);
            // Dekker sleep: 0.0% idle host CPU when guest audio is stopped.
            g2h_ring_->set_host_sleeping(true);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (g2h_ring_->readable_bytes() >= QIV_AUDIO_BYTES_PER_FRAME ||
                std::atomic_ref<uint32_t>(ctrl_->stream_state).load(std::memory_order_acquire) != QIV_AUDIO_STATE_STOPPED) {
                g2h_ring_->set_host_sleeping(false);
                continue;
            }
            HANDLE waits[2] = {stop_event_, bus_alloc_.doorbell_event};
            const DWORD wr = WaitForMultipleObjects(2u, waits, FALSE, INFINITE);
            g2h_ring_->set_host_sleeping(false);
            if (wr == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        if (!cfg_.enable_wasapi || muted_.load(std::memory_order_acquire)) {
            if (wasapi.started) {
                wasapi.shutdown();
            }
            using_silent_sink_.store(true, std::memory_order_release);
            drain_silent_chunk();
            HANDLE waits[2] = {stop_event_, bus_alloc_.doorbell_event};
            if (WaitForMultipleObjects(2u, waits, FALSE, 5u) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        if (!wasapi.started) {
            if (wasapi.open(cfg_.prefer_low_latency)) {
                using_silent_sink_.store(false, std::memory_order_release);
                active_period_frames_.store(wasapi.period_frames, std::memory_order_release);
                std::atomic_ref<uint32_t>(ctrl_->period_frames).store(wasapi.period_frames, std::memory_order_release);
            } else {
                // Graceful silent fallback on headless/unplugged audio endpoints with 250 ms backoff.
                using_silent_sink_.store(true, std::memory_order_release);
                drain_silent_chunk();
                HANDLE waits[2] = {stop_event_, bus_alloc_.doorbell_event};
                if (WaitForMultipleObjects(2u, waits, FALSE, 250u) == WAIT_OBJECT_0) {
                    break;
                }
                continue;
            }
        }

        UINT32 padding = 0u;
        const HRESULT pad_hr = wasapi.client3->GetCurrentPadding(&padding);
        if (FAILED(pad_hr)) {
            // AUDCLNT_E_DEVICE_INVALIDATED (unplugged headphones): tear down cleanly & fall back.
            wasapi.shutdown();
            using_silent_sink_.store(true, std::memory_order_release);
            continue;
        }

        const uint32_t cur_readable =
            static_cast<uint32_t>(g2h_ring_->readable_bytes() / QIV_AUDIO_BYTES_PER_FRAME);
        const WasapiWritePlan plan = plan_wasapi_write(
            wasapi.buffer_frames,
            padding,
            wasapi.period_frames,
            cur_readable,
            static_cast<uint32_t>(pcm_buf.size() / QIV_AUDIO_CHANNELS));

        if (plan.pcm_frames == 0u && plan.silent_frames == 0u) {
            // Either WASAPI buffer is full (avail == 0) or enough audio is already buffered while
            // waiting for the guest's next period. Wait on doorbell only when ring is empty.
            if (cur_readable == 0u && bus_alloc_.doorbell_event != nullptr) {
                g2h_ring_->set_host_sleeping(true);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (g2h_ring_->readable_bytes() >= QIV_AUDIO_BYTES_PER_FRAME) {
                    g2h_ring_->set_host_sleeping(false);
                    continue;
                }
                HANDLE waits[3] = {stop_event_, wasapi.render_event, bus_alloc_.doorbell_event};
                const DWORD wr = WaitForMultipleObjects(3u, waits, FALSE, 20u);
                g2h_ring_->set_host_sleeping(false);
                if (wr == WAIT_OBJECT_0) {
                    break;
                }
            } else {
                HANDLE waits[2] = {stop_event_, wasapi.render_event};
                const DWORD wr = WaitForMultipleObjects(2u, waits, FALSE, 20u);
                if (wr == WAIT_OBJECT_0) {
                    break;
                }
            }
            continue;
        }

        if (plan.pcm_frames > 0u) {
            const size_t popped_bytes = g2h_ring_->pop(
                std::as_writable_bytes(std::span<int16_t>(
                    pcm_buf.data(), static_cast<size_t>(plan.pcm_frames) * QIV_AUDIO_CHANNELS)));
            const uint32_t got_frames = static_cast<uint32_t>(popped_bytes / QIV_AUDIO_BYTES_PER_FRAME);
            if (got_frames == 0u) {
                continue;
            }
            BYTE* out_ptr = nullptr;
            if (FAILED(wasapi.render_client->GetBuffer(got_frames, &out_ptr)) || out_ptr == nullptr) {
                wasapi.shutdown();
                using_silent_sink_.store(true, std::memory_order_release);
                continue;
            }
            const uint16_t ch = wasapi.mix_channels;
            if (wasapi.mix_is_float) {
                auto* dst = reinterpret_cast<float*>(out_ptr);
                for (uint32_t f = 0u; f < got_frames; ++f) {
                    const float l = static_cast<float>(pcm_buf[f * 2u]) / 32768.0f;
                    const float r = static_cast<float>(pcm_buf[f * 2u + 1u]) / 32768.0f;
                    for (uint16_t c = 0u; c < ch; ++c) {
                        dst[static_cast<size_t>(f) * ch + c] = (c == 0u) ? l : ((c == 1u) ? r : 0.0f);
                    }
                }
            } else if (wasapi.mix_bits == 32u) {
                auto* dst = reinterpret_cast<int32_t*>(out_ptr);
                for (uint32_t f = 0u; f < got_frames; ++f) {
                    const int32_t l = static_cast<int32_t>(pcm_buf[f * 2u]) << 16;
                    const int32_t r = static_cast<int32_t>(pcm_buf[f * 2u + 1u]) << 16;
                    for (uint16_t c = 0u; c < ch; ++c) {
                        dst[static_cast<size_t>(f) * ch + c] = (c == 0u) ? l : ((c == 1u) ? r : 0);
                    }
                }
            } else {
                auto* dst = reinterpret_cast<int16_t*>(out_ptr);
                for (uint32_t f = 0u; f < got_frames; ++f) {
                    const int16_t l = pcm_buf[f * 2u];
                    const int16_t r = pcm_buf[f * 2u + 1u];
                    for (uint16_t c = 0u; c < ch; ++c) {
                        dst[static_cast<size_t>(f) * ch + c] = (c == 0u) ? l : ((c == 1u) ? r : 0);
                    }
                }
            }
            if (FAILED(wasapi.render_client->ReleaseBuffer(got_frames, 0u))) {
                wasapi.shutdown();
                using_silent_sink_.store(true, std::memory_order_release);
                continue;
            }
            const uint64_t total = frames_played_.fetch_add(got_frames, std::memory_order_acq_rel) + got_frames;
            std::atomic_ref<uint64_t>(ctrl_->frames_played).store(total, std::memory_order_release);
        } else if (plan.silent_frames > 0u) {
            BYTE* out_ptr = nullptr;
            if (FAILED(wasapi.render_client->GetBuffer(plan.silent_frames, &out_ptr)) || out_ptr == nullptr) {
                wasapi.shutdown();
                using_silent_sink_.store(true, std::memory_order_release);
                continue;
            }
            if (FAILED(wasapi.render_client->ReleaseBuffer(plan.silent_frames, AUDCLNT_BUFFERFLAGS_SILENT))) {
                wasapi.shutdown();
                using_silent_sink_.store(true, std::memory_order_release);
                continue;
            }
            const uint64_t u = underrun_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
            std::atomic_ref<uint64_t>(ctrl_->underrun_count).store(u, std::memory_order_release);
            // Wait briefly for next WASAPI period or fresh guest doorbell.
            HANDLE waits[3] = {stop_event_, wasapi.render_event, bus_alloc_.doorbell_event};
            const DWORD nwait = (bus_alloc_.doorbell_event != nullptr) ? 3u : 2u;
            if (WaitForMultipleObjects(nwait, waits, FALSE, 20u) == WAIT_OBJECT_0) {
                break;
            }
        }
    }

    wasapi.shutdown();
}

} // namespace qiv::devices
