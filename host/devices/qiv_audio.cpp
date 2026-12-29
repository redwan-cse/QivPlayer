// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_audio.hpp"

#include <Audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <span>
#include <string_view>
#include <vector>

namespace qiv::devices {

namespace {

constexpr uint32_t kDefaultPeriodFrames48k = 480u; // 10 ms @ 48 kHz
constexpr double kTwoPi = 6.28318530717958647692;
// Standard Windows PKEY_Device_FriendlyName ({a45c254e-df1c-4efd-8020-67d146a850e0}, pid 14).
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254eUL, 0xdf1cU, 0x4efdU, {0x80U, 0x20U, 0x67U, 0xd1U, 0x46U, 0xa8U, 0x50U, 0xe0U}},
    14UL,
};

std::string wide_to_utf8(const wchar_t* wstr) {
    if (wstr == nullptr || wstr[0] == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

bool utf8_to_wide_buf(std::string_view utf8, std::span<wchar_t> out) noexcept {
    if (utf8.empty() || out.size() < 2u || utf8.size() > 256u) {
        return false;
    }
    const int written = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
        out.data(), static_cast<int>(out.size() - 1u));
    if (written <= 0 || static_cast<size_t>(written) >= out.size()) {
        return false;
    }
    out[static_cast<size_t>(written)] = L'\0';
    return true;
}

struct ScopedCoTaskMemWstr {
    LPWSTR ptr = nullptr;
    ~ScopedCoTaskMemWstr() {
        if (ptr != nullptr) {
            CoTaskMemFree(ptr);
        }
    }
};

struct ScopedPropVariant {
    PROPVARIANT value{};
    ScopedPropVariant() { PropVariantInit(&value); }
    ~ScopedPropVariant() { (void)PropVariantClear(&value); }
};

bool open_endpoint_by_id_or_default(
    IMMDeviceEnumerator* enumerator,
    EDataFlow flow,
    std::string_view endpoint_id,
    Microsoft::WRL::ComPtr<IMMDevice>& out_device) noexcept {
    out_device.Reset();
    if (enumerator == nullptr) {
        return false;
    }
    if (!endpoint_id.empty() && endpoint_id != "default") {
        std::array<wchar_t, 260u> wid_buf{};
        if (utf8_to_wide_buf(endpoint_id, wid_buf)) {
            Microsoft::WRL::ComPtr<IMMDevice> specific;
            if (SUCCEEDED(enumerator->GetDevice(wid_buf.data(), &specific)) && specific) {
                DWORD state = 0u;
                if (SUCCEEDED(specific->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
                    out_device = std::move(specific);
                    return true;
                }
            }
        }
    }
    return SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &out_device)) &&
           static_cast<bool>(out_device);
}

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

    bool open(bool prefer_low_latency, std::string_view endpoint_id) noexcept {
        shutdown();
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator));
        if (FAILED(hr) || !enumerator) {
            return false;
        }
        if (!open_endpoint_by_id_or_default(enumerator.Get(), eRender, endpoint_id, device)) {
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
            WAVEFORMATEX pcm48{};
            pcm48.wFormatTag = WAVE_FORMAT_PCM;
            pcm48.nChannels = QIV_AUDIO_CHANNELS;
            pcm48.nSamplesPerSec = QIV_AUDIO_SAMPLE_RATE;
            pcm48.wBitsPerSample = 16u;
            pcm48.nBlockAlign = static_cast<WORD>(QIV_AUDIO_CHANNELS * 2u);
            pcm48.nAvgBytesPerSec = QIV_AUDIO_SAMPLE_RATE * pcm48.nBlockAlign;
            constexpr REFERENCE_TIME kTenMs = 100000;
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

struct WasapiCaptureSession {
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<IMMDevice> device;
    Microsoft::WRL::ComPtr<IAudioClient> client;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> capture_client;
    HANDLE capture_event = nullptr;
    HANDLE mmcss_handle = nullptr;
    uint32_t mix_rate = QIV_AUDIO_SAMPLE_RATE;
    uint16_t mix_channels = QIV_AUDIO_CHANNELS;
    uint16_t mix_bits = 32u;
    bool mix_is_float = true;
    bool started = false;

    void shutdown() noexcept {
        if (started && client) {
            (void)client->Stop();
            started = false;
        }
        if (mmcss_handle != nullptr) {
            (void)AvRevertMmThreadCharacteristics(mmcss_handle);
            mmcss_handle = nullptr;
        }
        capture_client.Reset();
        client.Reset();
        device.Reset();
        enumerator.Reset();
        if (capture_event != nullptr) {
            CloseHandle(capture_event);
            capture_event = nullptr;
        }
    }

    ~WasapiCaptureSession() { shutdown(); }

    bool open(std::string_view endpoint_id) noexcept {
        shutdown();
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator));
        if (FAILED(hr) || !enumerator) {
            shutdown();
            return false;
        }
        if (!open_endpoint_by_id_or_default(enumerator.Get(), eCapture, endpoint_id, device)) {
            shutdown();
            return false;
        }
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr) || !client) {
            shutdown();
            return false;
        }

        WAVEFORMATEX* mix_fmt = nullptr;
        hr = client->GetMixFormat(&mix_fmt);
        if (FAILED(hr) || mix_fmt == nullptr) {
            shutdown();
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

        capture_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (capture_event == nullptr) {
            CoTaskMemFree(mix_fmt);
            shutdown();
            return false;
        }

        // Prefer WASAPI AUTOCONVERTPCM into 48 kHz stereo S16_LE so 24-bit USB microphones and
        // multi-channel (>8 ch) studio interfaces convert cleanly without dropping packets;
        // fall back to raw mix_fmt if AUTOCONVERTPCM is unavailable on legacy drivers.
        constexpr REFERENCE_TIME kTwentyMs = 200000;
        WAVEFORMATEX pcm48{};
        pcm48.wFormatTag = WAVE_FORMAT_PCM;
        pcm48.nChannels = QIV_AUDIO_CHANNELS;
        pcm48.nSamplesPerSec = QIV_AUDIO_SAMPLE_RATE;
        pcm48.wBitsPerSample = 16u;
        pcm48.nBlockAlign = static_cast<WORD>(QIV_AUDIO_CHANNELS * 2u);
        pcm48.nAvgBytesPerSec = QIV_AUDIO_SAMPLE_RATE * pcm48.nBlockAlign;
        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            kTwentyMs,
            0,
            &pcm48,
            nullptr);
        if (SUCCEEDED(hr)) {
            mix_rate = QIV_AUDIO_SAMPLE_RATE;
            mix_channels = QIV_AUDIO_CHANNELS;
            mix_bits = 16u;
            mix_is_float = false;
        } else {
            hr = client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                kTwentyMs,
                0,
                mix_fmt,
                nullptr);
        }
        CoTaskMemFree(mix_fmt);
        if (FAILED(hr)) {
            shutdown();
            return false;
        }

        if (FAILED(client->SetEventHandle(capture_event)) ||
            FAILED(client->GetService(IID_PPV_ARGS(&capture_client))) ||
            !capture_client) {
            shutdown();
            return false;
        }

        DWORD task_idx = 0u;
        mmcss_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);
        if (FAILED(client->Start())) {
            shutdown();
            return false;
        }
        started = true;
        return true;
    }
};

constexpr int64_t kCaptureOpenRetryBackoffMs = 500;

[[nodiscard]] bool should_retry_capture_open(int64_t elapsed_ms, bool endpoint_changed) noexcept {
    return endpoint_changed || elapsed_ms >= kCaptureOpenRetryBackoffMs;
}

} // namespace

std::vector<AudioEndpointInfo> enumerate_audio_endpoints(bool capture) {
    std::vector<AudioEndpointInfo> out;
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = SUCCEEDED(com_hr);
    if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
        return out;
    }
    struct CoGuard {
        bool owned = false;
        ~CoGuard() {
            if (owned) {
                CoUninitialize();
            }
        }
    } com_guard{com_owned};

    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) || !enumerator) {
        return out;
    }

    const EDataFlow flow = capture ? eCapture : eRender;
    std::string default_id;
    {
        Microsoft::WRL::ComPtr<IMMDevice> def_dev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &def_dev)) && def_dev) {
            ScopedCoTaskMemWstr wid{};
            if (SUCCEEDED(def_dev->GetId(&wid.ptr)) && wid.ptr != nullptr) {
                default_id = wide_to_utf8(wid.ptr);
            }
        }
    }

    Microsoft::WRL::ComPtr<IMMDeviceCollection> coll;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll)) || !coll) {
        return out;
    }
    UINT count = 0u;
    if (FAILED(coll->GetCount(&count))) {
        return out;
    }
    out.reserve(count);
    for (UINT i = 0u; i < count; ++i) {
        Microsoft::WRL::ComPtr<IMMDevice> dev;
        if (FAILED(coll->Item(i, &dev)) || !dev) {
            continue;
        }
        ScopedCoTaskMemWstr wid{};
        if (FAILED(dev->GetId(&wid.ptr)) || wid.ptr == nullptr) {
            continue;
        }
        const std::string id = wide_to_utf8(wid.ptr);
        if (id.empty()) {
            continue;
        }
        std::string name = id;
        Microsoft::WRL::ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            ScopedPropVariant pv{};
            if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &pv.value)) &&
                pv.value.vt == VT_LPWSTR && pv.value.pwszVal != nullptr) {
                const std::string friendly = wide_to_utf8(pv.value.pwszVal);
                if (!friendly.empty()) {
                    name = friendly;
                }
            }
        }
        out.push_back(AudioEndpointInfo{
            .id = id,
            .friendly_name = std::move(name),
            .is_default = (!default_id.empty() && id == default_id),
        });
    }
    return out;
}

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
    if (capture_wake_event_ != nullptr) {
        CloseHandle(capture_wake_event_);
        capture_wake_event_ = nullptr;
    }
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
    dev->output_endpoint_id_ = cfg.output_endpoint_id.empty() ? "default" : cfg.output_endpoint_id;
    dev->input_endpoint_id_ = cfg.input_endpoint_id.empty() ? "default" : cfg.input_endpoint_id;
    dev->muted_.store(cfg.initial_muted, std::memory_order_release);

    dev->stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    dev->capture_wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (dev->stop_event_ == nullptr || dev->capture_wake_event_ == nullptr) {
        return std::unexpected("QivAudioDevice::create: CreateEventW failed");
    }

    constexpr size_t kG2hBytes = sizeof(QivRingHeader) + QIV_AUDIO_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_AUDIO_G2H_OFFSET, kG2hBytes)) {
        return std::unexpected("QivAudioDevice::create: failed initializing audio g2h SPSC ring");
    }
    auto g2h = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_AUDIO_G2H_OFFSET, kG2hBytes);
    if (!g2h.has_value()) {
        return std::unexpected("QivAudioDevice::create: failed attaching audio g2h SPSC ring");
    }
    dev->g2h_ring_.emplace(*g2h);

    constexpr size_t kH2gBytes = sizeof(QivRingHeader) + QIV_AUDIO_H2G_RING_CAPACITY;
    if (cfg.enable_capture) {
        if (!qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_AUDIO_H2G_OFFSET, kH2gBytes)) {
            return std::unexpected("QivAudioDevice::create: failed initializing audio h2g capture ring");
        }
        auto h2g = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_AUDIO_H2G_OFFSET, kH2gBytes);
        if (!h2g.has_value()) {
            return std::unexpected("QivAudioDevice::create: failed attaching audio h2g capture ring");
        }
        dev->h2g_ring_.emplace(*h2g);
    }

    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_AUDIO_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivAudioControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_AUDIO_MAGIC;
    dev->ctrl_->version = QIV_AUDIO_VERSION;
    dev->ctrl_->g2h_ring_offset = QIV_AUDIO_G2H_OFFSET;
    dev->ctrl_->g2h_ring_size = static_cast<uint32_t>(kG2hBytes);
    dev->ctrl_->sample_rate = QIV_AUDIO_SAMPLE_RATE;
    dev->ctrl_->channels = QIV_AUDIO_CHANNELS;
    dev->ctrl_->format = QIV_AUDIO_FMT_S16_LE;
    dev->ctrl_->period_frames = kDefaultPeriodFrames48k;
    if (cfg.enable_capture) {
        dev->ctrl_->features = QIV_AUDIO_FEAT_CAPTURE;
        dev->ctrl_->h2g_ring_offset = QIV_AUDIO_H2G_OFFSET;
        dev->ctrl_->h2g_ring_size = static_cast<uint32_t>(kH2gBytes);
        dev->ctrl_->capture_state = QIV_AUDIO_STATE_STOPPED;
        dev->ctrl_->capture_sample_rate = QIV_AUDIO_SAMPLE_RATE;
        dev->ctrl_->capture_channels = QIV_AUDIO_CHANNELS;
        dev->ctrl_->capture_format = QIV_AUDIO_FMT_S16_LE;
        dev->ctrl_->capture_period_frames = kDefaultPeriodFrames48k;
    }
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
    if (cfg_.enable_capture && h2g_ring_.has_value()) {
        capture_thread_ = std::thread([this]() { capture_entry(); });
    }
}

void QivAudioDevice::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_ != nullptr) {
        SetEvent(stop_event_);
    }
    if (capture_wake_event_ != nullptr) {
        SetEvent(capture_wake_event_);
    }
    if (capture_thread_.joinable()) {
        capture_thread_.join();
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

void QivAudioDevice::set_minimized_muted(bool muted) noexcept {
    minimized_muted_.store(muted, std::memory_order_release);
    if (bus_alloc_.doorbell_event != nullptr) {
        SetEvent(bus_alloc_.doorbell_event);
    }
}

void QivAudioDevice::set_output_endpoint(std::string endpoint_id) {
    std::string normalized = endpoint_id.empty() ? std::string("default") : std::move(endpoint_id);
    {
        std::lock_guard<std::mutex> lk(endpoint_mu_);
        if (output_endpoint_id_ == normalized) {
            return;
        }
        output_endpoint_id_ = std::move(normalized);
    }
    output_endpoint_gen_.fetch_add(1u, std::memory_order_acq_rel);
    if (bus_alloc_.doorbell_event != nullptr) {
        SetEvent(bus_alloc_.doorbell_event);
    }
}

void QivAudioDevice::set_input_endpoint(std::string endpoint_id) {
    std::string normalized = endpoint_id.empty() ? std::string("default") : std::move(endpoint_id);
    {
        std::lock_guard<std::mutex> lk(endpoint_mu_);
        if (input_endpoint_id_ == normalized) {
            return;
        }
        input_endpoint_id_ = std::move(normalized);
    }
    input_endpoint_gen_.fetch_add(1u, std::memory_order_acq_rel);
    if (capture_wake_event_ != nullptr) {
        SetEvent(capture_wake_event_);
    }
}

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
void QivAudioDevice::set_test_capture_tone_hz(uint32_t hz) noexcept {
    test_capture_tone_hz_.store(hz, std::memory_order_release);
    if (capture_wake_event_ != nullptr) {
        SetEvent(capture_wake_event_);
    }
}
#endif

std::string QivAudioDevice::current_output_endpoint_id() const {
    std::lock_guard<std::mutex> lk(endpoint_mu_);
    return output_endpoint_id_;
}

std::string QivAudioDevice::current_input_endpoint_id() const {
    std::lock_guard<std::mutex> lk(endpoint_mu_);
    return input_endpoint_id_;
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
    using_silent_sink_.store(true, std::memory_order_release);
    capture_active_.store(false, std::memory_order_release);
    if (g2h_ring_.has_value()) {
        g2h_ring_->set_host_sleeping(false);
    }
    failed_.store(true, std::memory_order_release);
    std::fputs("[QivAudio] worker stopped on exception (device down until VM restart): ", stderr);
    std::fputs(why != nullptr ? why : "unknown", stderr);
    std::fputs("\n", stderr);
    std::fflush(stderr);
}

#if defined(__clang__)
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

#if defined(__clang__)
__attribute__((no_sanitize("address")))
#endif
void QivAudioDevice::capture_entry() noexcept {
    try {
        capture_loop();
    } catch (const std::exception& e) {
        fail_device(e.what());
    } catch (...) {
        fail_device("unknown capture exception");
    }
}

void QivAudioDevice::push_capture_frames(std::span<const int16_t> stereo_frames) noexcept {
    if (!h2g_ring_.has_value() || stereo_frames.empty()) {
        return;
    }
    const size_t total_frames = stereo_frames.size() / QIV_AUDIO_CHANNELS;
    size_t frame_off = 0u;
    bool need_irq = false;
    while (frame_off < total_frames) {
        const uint32_t writable_frames =
            h2g_ring_->writable_bytes() / QIV_AUDIO_BYTES_PER_FRAME;
        if (writable_frames == 0u) {
            const uint64_t ov = capture_overruns_.fetch_add(1u, std::memory_order_relaxed) + 1u;
            std::atomic_ref<uint64_t>(ctrl_->capture_overruns).store(ov, std::memory_order_release);
            break;
        }
        const size_t chunk_frames = std::min<size_t>(total_frames - frame_off, writable_frames);
        const auto bytes = std::as_bytes(
            stereo_frames.subspan(frame_off * QIV_AUDIO_CHANNELS, chunk_frames * QIV_AUDIO_CHANNELS));
        bool ring_db = false;
        if (!h2g_ring_->push(bytes, ring_db)) {
            const uint64_t ov = capture_overruns_.fetch_add(1u, std::memory_order_relaxed) + 1u;
            std::atomic_ref<uint64_t>(ctrl_->capture_overruns).store(ov, std::memory_order_release);
            break;
        }
        if (ring_db) {
            need_irq = true;
        }
        const uint64_t tot = frames_captured_.fetch_add(chunk_frames, std::memory_order_acq_rel) + chunk_frames;
        std::atomic_ref<uint64_t>(ctrl_->frames_captured).store(tot, std::memory_order_release);
        frame_off += chunk_frames;
    }
    if (need_irq && bus_ != nullptr) {
        bus_->raise_device_irq(bus_alloc_.slot);
    }
}

void QivAudioDevice::capture_loop() {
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

    WasapiCaptureSession cap{};
    struct CapGuard {
        WasapiCaptureSession& s;
        ~CapGuard() { s.shutdown(); }
    } cap_guard{cap};

    uint32_t opened_gen = input_endpoint_gen_.load(std::memory_order_acquire);
    bool have_open_fail = false;
    auto last_open_fail = std::chrono::steady_clock::now();
    double tone_phase = 0.0;
    std::vector<int16_t> converted;
    converted.reserve(2048u * QIV_AUDIO_CHANNELS);

    while (!stop_flag_.load(std::memory_order_acquire)) {
        const uint32_t cstate =
            std::atomic_ref<uint32_t>(ctrl_->capture_state).load(std::memory_order_acquire);
        if (cstate == QIV_AUDIO_STATE_STOPPED) {
            if (cap.started) {
                cap.shutdown();
            }
            have_open_fail = false;
            capture_active_.store(false, std::memory_order_release);
            HANDLE waits[2] = {stop_event_, capture_wake_event_};
            const DWORD wr = WaitForMultipleObjects(2u, waits, FALSE, INFINITE);
            if (wr == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
        const uint32_t tone_hz = test_capture_tone_hz_.load(std::memory_order_acquire);
#else
        constexpr uint32_t tone_hz = 0u;
#endif
        if (tone_hz > 0u || !cfg_.enable_wasapi) {
            if (cap.started) {
                cap.shutdown();
            }
            capture_active_.store(true, std::memory_order_release);
            // Emit 10 ms (480 frames) of deterministic test tone or zero silence.
            converted.assign(kDefaultPeriodFrames48k * QIV_AUDIO_CHANNELS, 0);
            if (tone_hz > 0u) {
                const double phase_inc = kTwoPi * static_cast<double>(tone_hz) /
                                         static_cast<double>(QIV_AUDIO_SAMPLE_RATE);
                for (uint32_t f = 0u; f < kDefaultPeriodFrames48k; ++f) {
                    const auto sample = static_cast<int16_t>(std::sin(tone_phase) * 16000.0);
                    converted[f * 2u] = sample;
                    converted[f * 2u + 1u] = sample;
                    tone_phase += phase_inc;
                    if (tone_phase >= kTwoPi) {
                        tone_phase -= kTwoPi;
                    }
                }
            } else {
                (void)tone_phase;
            }
            push_capture_frames(converted);
            HANDLE waits[2] = {stop_event_, capture_wake_event_};
            if (WaitForMultipleObjects(2u, waits, FALSE, 10u) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        const uint32_t cur_gen = input_endpoint_gen_.load(std::memory_order_acquire);
        const bool endpoint_changed = (cur_gen != opened_gen);
        if (cap.started && endpoint_changed) {
            cap.shutdown();
        }
        if (!cap.started) {
            const auto now = std::chrono::steady_clock::now();
            const int64_t elapsed_ms =
                have_open_fail
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(now - last_open_fail).count()
                    : kCaptureOpenRetryBackoffMs;
            const bool try_open = !have_open_fail || should_retry_capture_open(elapsed_ms, endpoint_changed);
            opened_gen = cur_gen;
            if (!try_open || !cap.open(current_input_endpoint_id())) {
                if (try_open) {
                    have_open_fail = true;
                    last_open_fail = now;
                }
                // No physical microphone or endpoint busy -> paced silent capture fallback (500 ms open backoff).
                capture_active_.store(true, std::memory_order_release);
                converted.assign(kDefaultPeriodFrames48k * QIV_AUDIO_CHANNELS, 0);
                push_capture_frames(converted);
                HANDLE waits[2] = {stop_event_, capture_wake_event_};
                if (WaitForMultipleObjects(2u, waits, FALSE, 10u) == WAIT_OBJECT_0) {
                    break;
                }
                continue;
            }
            have_open_fail = false;
            capture_active_.store(true, std::memory_order_release);
            // Re-check stop/capture_state immediately after open() to avoid an extra 25 ms teardown delay.
            if (stop_flag_.load(std::memory_order_acquire) ||
                std::atomic_ref<uint32_t>(ctrl_->capture_state).load(std::memory_order_acquire) ==
                    QIV_AUDIO_STATE_STOPPED) {
                continue;
            }
        }

        HANDLE waits[3] = {stop_event_, capture_wake_event_, cap.capture_event};
        const DWORD wr = WaitForMultipleObjects(3u, waits, FALSE, 25u);
        if (wr == WAIT_OBJECT_0) {
            break;
        }
        if (std::atomic_ref<uint32_t>(ctrl_->capture_state).load(std::memory_order_acquire) ==
            QIV_AUDIO_STATE_STOPPED) {
            continue;
        }

        for (;;) {
            UINT32 packet_frames = 0u;
            const HRESULT nph = cap.capture_client->GetNextPacketSize(&packet_frames);
            if (FAILED(nph)) {
                // Unplugged microphone (AUDCLNT_E_DEVICE_INVALIDATED) -> tear down & fallback cleanly.
                cap.shutdown();
                break;
            }
            if (packet_frames == 0u) {
                break;
            }
            BYTE* data_ptr = nullptr;
            UINT32 num_frames = 0u;
            DWORD flags = 0u;
            if (FAILED(cap.capture_client->GetBuffer(&data_ptr, &num_frames, &flags, nullptr, nullptr))) {
                cap.shutdown();
                break;
            }
            const bool is_silent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u) || (data_ptr == nullptr);
            size_t out_frames = 0u;
            if (is_silent) {
                const uint32_t rate = cap.mix_rate > 0u ? cap.mix_rate : QIV_AUDIO_SAMPLE_RATE;
                const uint64_t dst_u64 =
                    (static_cast<uint64_t>(num_frames) * QIV_AUDIO_SAMPLE_RATE + (rate / 2u)) / rate;
                out_frames = static_cast<size_t>(std::clamp<uint64_t>(dst_u64, 0ULL, 65536ULL));
                converted.assign(out_frames * QIV_AUDIO_CHANNELS, 0);
            } else {
                const size_t bytes_per_frame =
                    static_cast<size_t>(cap.mix_channels) * static_cast<size_t>(cap.mix_bits / 8u);
                const size_t src_bytes = static_cast<size_t>(num_frames) * bytes_per_frame;
                out_frames = convert_capture_pcm_to_48k_s16le(
                    std::span<const std::byte>(reinterpret_cast<const std::byte*>(data_ptr), src_bytes),
                    cap.mix_rate,
                    cap.mix_channels,
                    cap.mix_bits,
                    cap.mix_is_float,
                    false,
                    converted);
            }
            (void)cap.capture_client->ReleaseBuffer(num_frames);
            if (out_frames > 0u) {
                push_capture_frames(converted);
            }
        }
    }

    cap.shutdown();
    capture_active_.store(false, std::memory_order_release);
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
    uint32_t opened_out_gen = output_endpoint_gen_.load(std::memory_order_acquire);

    auto sync_capture_wake = [&]() noexcept {
        if (capture_wake_event_ == nullptr || !cfg_.enable_capture) {
            return;
        }
        const bool want_cap =
            std::atomic_ref<uint32_t>(ctrl_->capture_state).load(std::memory_order_acquire) !=
            QIV_AUDIO_STATE_STOPPED;
        if (want_cap != capture_active_.load(std::memory_order_acquire)) {
            SetEvent(capture_wake_event_);
        }
    };

    while (!stop_flag_.load(std::memory_order_acquire)) {
        sync_capture_wake();

        const uint32_t state = std::atomic_ref<uint32_t>(ctrl_->stream_state).load(std::memory_order_acquire);
        const uint32_t readable_frames =
            static_cast<uint32_t>(g2h_ring_->readable_bytes() / QIV_AUDIO_BYTES_PER_FRAME);

        if (state == QIV_AUDIO_STATE_STOPPED && readable_frames == 0u) {
            if (wasapi.started) {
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
            // Dekker sleep: 0.0% idle host CPU when guest audio playback is stopped.
            g2h_ring_->set_host_sleeping(true);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            sync_capture_wake();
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
            if (capture_wake_event_ != nullptr && cfg_.enable_capture) {
                SetEvent(capture_wake_event_);
            }
            continue;
        }

        if (!cfg_.enable_wasapi || is_effectively_muted()) {
            if (wasapi.started) {
                wasapi.shutdown();
            }
            using_silent_sink_.store(true, std::memory_order_release);
            drain_silent_chunk();
            HANDLE waits[2] = {stop_event_, bus_alloc_.doorbell_event};
            const DWORD wr = WaitForMultipleObjects(2u, waits, FALSE, 5u);
            if (wr == WAIT_OBJECT_0) {
                break;
            }
            if (wr == WAIT_OBJECT_0 + 1u && capture_wake_event_ != nullptr && cfg_.enable_capture) {
                SetEvent(capture_wake_event_);
            }
            continue;
        }

        const uint32_t cur_out_gen = output_endpoint_gen_.load(std::memory_order_acquire);
        if (wasapi.started && cur_out_gen != opened_out_gen) {
            wasapi.shutdown();
        }
        if (!wasapi.started) {
            opened_out_gen = cur_out_gen;
            if (wasapi.open(cfg_.prefer_low_latency, current_output_endpoint_id())) {
                using_silent_sink_.store(false, std::memory_order_release);
                active_period_frames_.store(wasapi.period_frames, std::memory_order_release);
                std::atomic_ref<uint32_t>(ctrl_->period_frames).store(wasapi.period_frames, std::memory_order_release);
            } else {
                using_silent_sink_.store(true, std::memory_order_release);
                drain_silent_chunk();
                HANDLE waits[2] = {stop_event_, bus_alloc_.doorbell_event};
                const DWORD wr = WaitForMultipleObjects(2u, waits, FALSE, 250u);
                if (wr == WAIT_OBJECT_0) {
                    break;
                }
                if (wr == WAIT_OBJECT_0 + 1u && capture_wake_event_ != nullptr && cfg_.enable_capture) {
                    SetEvent(capture_wake_event_);
                }
                continue;
            }
        }

        UINT32 padding = 0u;
        const HRESULT pad_hr = wasapi.client3->GetCurrentPadding(&padding);
        if (FAILED(pad_hr)) {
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
                if (wr == WAIT_OBJECT_0 + 2u && capture_wake_event_ != nullptr && cfg_.enable_capture) {
                    SetEvent(capture_wake_event_);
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
            HANDLE waits[3] = {stop_event_, wasapi.render_event, bus_alloc_.doorbell_event};
            const DWORD nwait = (bus_alloc_.doorbell_event != nullptr) ? 3u : 2u;
            const DWORD wr = WaitForMultipleObjects(nwait, waits, FALSE, 20u);
            if (wr == WAIT_OBJECT_0) {
                break;
            }
            if (wr == WAIT_OBJECT_0 + 2u && capture_wake_event_ != nullptr && cfg_.enable_capture) {
                SetEvent(capture_wake_event_);
            }
        }
    }

    wasapi.shutdown();
}

} // namespace qiv::devices
