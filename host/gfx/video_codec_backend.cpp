// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/video_codec_backend.hpp"

#include <qiv/video_wire_validation.hpp>

#include <Windows.h>
#include <codecapi.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qiv::gfx {

namespace {

using Microsoft::WRL::ComPtr;
using qiv::devices::VideoCreateParams;
using qiv::devices::VideoSubmitRequest;
using qiv::devices::VideoSubmitResult;

// Standard Media Foundation video subtypes (explicitly declared for cross-SDK stability).
constexpr GUID kGuidVp90 = {
    0x30395056u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u}};
constexpr GUID kGuidAv1 = {
    0x31305641u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u}};

// Standard DXVA2 / D3D11VA hardware decoder profile GUIDs (explicitly declared for cross-SDK stability).
constexpr GUID kProfileH264VldNoFgt = {
    0x1B81BE68u, 0xA0C7u, 0x11D3u, {0xB9u, 0x84u, 0x00u, 0xC0u, 0x4Fu, 0x2Eu, 0x73u, 0xC5u}};
constexpr GUID kProfileH264VldFgt = {
    0x1B81BE69u, 0xA0C7u, 0x11D3u, {0xB9u, 0x84u, 0x00u, 0xC0u, 0x4Fu, 0x2Eu, 0x73u, 0xC5u}};
constexpr GUID kProfileHevcVldMain = {
    0x5B11D51Bu, 0x2F4Cu, 0x4452u, {0xBCu, 0xC3u, 0x09u, 0xF2u, 0xA1u, 0x16u, 0x0Cu, 0xC0u}};
constexpr GUID kProfileHevcVldMain10 = {
    0x107AF0E0u, 0xEF1Au, 0x4D19u, {0xABu, 0xA8u, 0x67u, 0xA1u, 0x63u, 0x07u, 0x3Du, 0x13u}};
constexpr GUID kProfileVp9VldProfile0 = {
    0x463707F8u, 0xA1D0u, 0x4585u, {0x87u, 0x6Du, 0x83u, 0xAAu, 0x6Du, 0x60u, 0xB8u, 0x9Eu}};
constexpr GUID kProfileVp9Vld10BitProfile2 = {
    0xA4C749EFu, 0x6ECFu, 0x48AAu, {0x84u, 0x48u, 0x50u, 0xA7u, 0xA1u, 0x16u, 0x5Fu, 0xF7u}};
constexpr GUID kProfileAv1VldProfile0 = {
    0xB8BE4CCBu, 0xCF53u, 0x46BAu, {0x8Du, 0x59u, 0xD6u, 0xB8u, 0xA6u, 0xDAu, 0x5Du, 0x2Au}};

template <typename Fn>
[[nodiscard]] Fn load_proc(HMODULE mod, const char* name) noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(GetProcAddress(mod, name));
    return reinterpret_cast<Fn>(addr);
}

struct MfApi {
    using FnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
    using FnMFShutdown = HRESULT(STDAPICALLTYPE*)();
    using FnMFTEnumEx = HRESULT(STDAPICALLTYPE*)(
        GUID, UINT32, const MFT_REGISTER_TYPE_INFO*, const MFT_REGISTER_TYPE_INFO*, IMFActivate***, UINT32*);
    using FnMFCreateDXGIDeviceManager = HRESULT(STDAPICALLTYPE*)(UINT*, IMFDXGIDeviceManager**);
    using FnMFCreateMediaType = HRESULT(STDAPICALLTYPE*)(IMFMediaType**);
    using FnMFCreateSample = HRESULT(STDAPICALLTYPE*)(IMFSample**);
    using FnMFCreateMemoryBuffer = HRESULT(STDAPICALLTYPE*)(DWORD, IMFMediaBuffer**);
    using FnMFCreateDXGISurfaceBuffer = HRESULT(STDAPICALLTYPE*)(REFIID, IUnknown*, UINT, BOOL, IMFMediaBuffer**);

    HMODULE module = nullptr;
    FnMFStartup startup = nullptr;
    FnMFShutdown shutdown = nullptr;
    FnMFTEnumEx mft_enum_ex = nullptr;
    FnMFCreateDXGIDeviceManager create_dxgi_mgr = nullptr;
    FnMFCreateMediaType create_media_type = nullptr;
    FnMFCreateSample create_sample = nullptr;
    FnMFCreateMemoryBuffer create_memory_buffer = nullptr;
    FnMFCreateDXGISurfaceBuffer create_dxgi_surface_buffer = nullptr;
    bool mf_started = false;

    [[nodiscard]] bool init() noexcept {
        module = LoadLibraryW(L"mfplat.dll");
        if (module == nullptr) {
            return false;
        }
        startup = load_proc<FnMFStartup>(module, "MFStartup");
        shutdown = load_proc<FnMFShutdown>(module, "MFShutdown");
        mft_enum_ex = load_proc<FnMFTEnumEx>(module, "MFTEnumEx");
        create_dxgi_mgr = load_proc<FnMFCreateDXGIDeviceManager>(module, "MFCreateDXGIDeviceManager");
        create_media_type = load_proc<FnMFCreateMediaType>(module, "MFCreateMediaType");
        create_sample = load_proc<FnMFCreateSample>(module, "MFCreateSample");
        create_memory_buffer = load_proc<FnMFCreateMemoryBuffer>(module, "MFCreateMemoryBuffer");
        create_dxgi_surface_buffer = load_proc<FnMFCreateDXGISurfaceBuffer>(module, "MFCreateDXGISurfaceBuffer");
        if (startup == nullptr || shutdown == nullptr || mft_enum_ex == nullptr ||
            create_dxgi_mgr == nullptr || create_media_type == nullptr ||
            create_sample == nullptr || create_memory_buffer == nullptr ||
            create_dxgi_surface_buffer == nullptr) {
            FreeLibrary(module);
            module = nullptr;
            return false;
        }
        if (FAILED(startup(MF_VERSION, MFSTARTUP_LITE))) {
            FreeLibrary(module);
            module = nullptr;
            return false;
        }
        mf_started = true;
        return true;
    }

    void teardown() noexcept {
        if (mf_started && shutdown != nullptr) {
            (void)shutdown();
            mf_started = false;
        }
        if (module != nullptr) {
            FreeLibrary(module);
            module = nullptr;
        }
    }
};

// Scoped COM MTA initializer safe to nest on arbitrary worker threads.
struct ScopedComMta {
    bool need_uninit = false;
    ScopedComMta() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        need_uninit = SUCCEEDED(hr);
    }
    ~ScopedComMta() noexcept {
        if (need_uninit) {
            CoUninitialize();
        }
    }
    ScopedComMta(const ScopedComMta&) = delete;
    ScopedComMta& operator=(const ScopedComMta&) = delete;
};

[[nodiscard]] GUID subtype_for_codec(uint32_t codec_id) noexcept {
    switch (codec_id) {
        case QIV_VIDEO_CODEC_ID_AVC_DEC:
        case QIV_VIDEO_CODEC_ID_AVC_ENC:
            return MFVideoFormat_H264;
        case QIV_VIDEO_CODEC_ID_HEVC_DEC:
        case QIV_VIDEO_CODEC_ID_HEVC_ENC:
            return MFVideoFormat_HEVC;
        case QIV_VIDEO_CODEC_ID_VP9_DEC:
            return kGuidVp90;
        case QIV_VIDEO_CODEC_ID_AV1_DEC:
            return kGuidAv1;
        default:
            return GUID_NULL;
    }
}

void shutdown_mft(IMFTransform* mft) noexcept {
    if (mft == nullptr) {
        return;
    }
    ComPtr<IMFShutdown> sd;
    if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&sd))) && sd) {
        (void)sd->Shutdown();
    }
}

// Refcounted non-blocking IMFAsyncCallback pump for async hardware MFTs (NVIDIA/AMD/Intel).
// Ensures destroy_session() / shutdown() can abort any wait immediately without deadlocking
// IMFMediaEventGenerator::GetEvent and without use-after-free on late MF workqueue callbacks.
class AsyncMftEventPump final : public IMFAsyncCallback {
public:
    explicit AsyncMftEventPump(IMFMediaEventGenerator* gen) noexcept : gen_(gen) {
        wake_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    AsyncMftEventPump(const AsyncMftEventPump&) = delete;
    AsyncMftEventPump& operator=(const AsyncMftEventPump&) = delete;

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (n == 0u) {
            delete this;
        }
        return n;
    }

    // IMFAsyncCallback
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD* flags, DWORD* queue) override {
        if (flags != nullptr) {
            *flags = 0u;
        }
        if (queue != nullptr) {
            *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* result) override {
        if (stopped_.load(std::memory_order_acquire)) {
            return S_OK;
        }
        ComPtr<IMFMediaEventGenerator> gen;
        {
            std::lock_guard lock(mutex_);
            if (stopped_.load(std::memory_order_acquire) || !gen_) {
                return S_OK;
            }
            gen = gen_;
        }
        ComPtr<IMFMediaEvent> evt;
        const HRESULT hr = gen->EndGetEvent(result, &evt);
        if (SUCCEEDED(hr) && evt) {
            MediaEventType type = MEUnknown;
            if (SUCCEEDED(evt->GetType(&type))) {
                std::lock_guard lock(mutex_);
                if (!stopped_.load(std::memory_order_acquire)) {
                    if (type == METransformNeedInput) {
                        ++need_input_count_;
                    } else if (type == METransformHaveOutput) {
                        ++have_output_count_;
                    } else if (type == METransformDrainComplete) {
                        drain_complete_ = true;
                    } else if (type == MEError) {
                        error_seen_ = true;
                    }
                    if (wake_event_ != nullptr) {
                        SetEvent(wake_event_);
                    }
                }
            }
            if (!stopped_.load(std::memory_order_acquire)) {
                (void)gen->BeginGetEvent(this, nullptr);
            }
        } else {
            std::lock_guard lock(mutex_);
            error_seen_ = true;
            if (wake_event_ != nullptr) {
                SetEvent(wake_event_);
            }
        }
        return S_OK;
    }

    [[nodiscard]] bool start() noexcept {
        if (wake_event_ == nullptr || stop_event_ == nullptr || !gen_) {
            return false;
        }
        return SUCCEEDED(gen_->BeginGetEvent(this, nullptr));
    }

    void reset_counters() noexcept {
        std::lock_guard lock(mutex_);
        need_input_count_ = 0u;
        have_output_count_ = 0u;
        drain_complete_ = false;
        error_seen_ = false;
        if (wake_event_ != nullptr) {
            ResetEvent(wake_event_);
        }
    }

    void stop() noexcept {
        stopped_.store(true, std::memory_order_release);
        {
            std::lock_guard lock(mutex_);
            gen_.Reset();
        }
        if (stop_event_ != nullptr) {
            SetEvent(stop_event_);
        }
        if (wake_event_ != nullptr) {
            SetEvent(wake_event_);
        }
    }

    [[nodiscard]] bool consume_need_input(uint32_t timeout_ms) noexcept {
        return wait_predicate(timeout_ms, [this]() {
            if (need_input_count_ > 0u) {
                --need_input_count_;
                return true;
            }
            return false;
        });
    }

    [[nodiscard]] bool consume_have_output(uint32_t timeout_ms, bool& out_drain_done) noexcept {
        out_drain_done = false;
        return wait_predicate(timeout_ms, [this, &out_drain_done]() {
            if (have_output_count_ > 0u) {
                --have_output_count_;
                return true;
            }
            if (drain_complete_) {
                out_drain_done = true;
                return true;
            }
            return false;
        });
    }

private:
    ~AsyncMftEventPump() noexcept {
        if (wake_event_ != nullptr) {
            CloseHandle(wake_event_);
            wake_event_ = nullptr;
        }
        if (stop_event_ != nullptr) {
            CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
    }

    template <typename Pred>
    [[nodiscard]] bool wait_predicate(uint32_t timeout_ms, Pred&& pred) noexcept {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                if (pred()) {
                    return true;
                }
                if (stopped_.load(std::memory_order_acquire) || error_seen_) {
                    return false;
                }
                if (wake_event_ != nullptr) {
                    ResetEvent(wake_event_);
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const DWORD rem_ms = static_cast<DWORD>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            HANDLE handles[2] = {wake_event_, stop_event_};
            const DWORD w = WaitForMultipleObjects(2u, handles, FALSE, std::max<DWORD>(1u, rem_ms));
            if (w == WAIT_OBJECT_0 + 1u || w == WAIT_FAILED) {
                return false;
            }
        }
    }

    std::atomic<ULONG> ref_count_{1u};
    std::atomic<bool> stopped_{false};
    std::mutex mutex_;
    ComPtr<IMFMediaEventGenerator> gen_;
    HANDLE wake_event_ = nullptr;
    HANDLE stop_event_ = nullptr;
    uint32_t need_input_count_ = 0u;
    uint32_t have_output_count_ = 0u;
    bool drain_complete_ = false;
    bool error_seen_ = false;
};

[[nodiscard]] bool has_annexb_sps_nal(std::span<const uint8_t> data, bool is_hevc) noexcept {
    for (size_t i = 0u; i + 4u < data.size(); ++i) {
        size_t hdr_off = 0u;
        if (data[i] == 0u && data[i + 1u] == 0u && data[i + 2u] == 1u) {
            hdr_off = i + 3u;
        } else if (i + 5u < data.size() && data[i] == 0u && data[i + 1u] == 0u &&
                   data[i + 2u] == 0u && data[i + 3u] == 1u) {
            hdr_off = i + 4u;
        } else {
            continue;
        }
        if (is_hevc) {
            const uint8_t nal_type = static_cast<uint8_t>((data[hdr_off] >> 1u) & 0x3Fu);
            if (nal_type == 32u || nal_type == 33u) {
                return true;
            }
        } else {
            const uint8_t nal_type = static_cast<uint8_t>(data[hdr_off] & 0x1Fu);
            if (nal_type == 7u) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

struct MfD3D11VideoBackend::Impl {
    static constexpr size_t kEncNv12PoolSize = MfD3D11VideoBackend::kEncoderInputPoolSize;

    struct Session {
        uint32_t session_id = 0u;
        uint32_t codec_id = 0u;
        bool is_encoder = false;
        bool is_async = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t coded_width = 0u;
        uint32_t coded_height = 0u;
        uint16_t crop_left = 0u;
        uint16_t crop_top = 0u;
        uint16_t crop_right = 0u;
        uint16_t crop_bottom = 0u;
        uint32_t bitrate_bps = 4'000'000u;
        uint32_t fps = 30u;
        uint32_t intra_period = 30u;
        uint32_t color_aspect = QIV_VIDEO_COLOR_BT709;
        bool output_provides_samples = false;
        uint32_t output_min_bytes = 0u;
        bool format_changed_pending = false;
        uint32_t enc_pool_idx = 0u;

        ComPtr<IMFTransform> mft;
        ComPtr<AsyncMftEventPump> async_pump;
        std::vector<uint8_t> cached_csd;

        // Per-session ID3D11VideoProcessor + keyed-mutex NT-handle shared RGBA texture for AngleBackend bridge.
        ComPtr<ID3D11VideoProcessorEnumerator> vp_enum;
        ComPtr<ID3D11VideoProcessor> vp;
        uint32_t vp_src_w = 0u;
        uint32_t vp_src_h = 0u;
        uint32_t vp_dst_w = 0u;
        uint32_t vp_dst_h = 0u;

        ComPtr<ID3D11Texture2D> shared_rgba_tex;
        ComPtr<IDXGIKeyedMutex> shared_rgba_km;
        HANDLE shared_rgba_nt = nullptr;
        uint32_t shared_rgba_w = 0u;
        uint32_t shared_rgba_h = 0u;

        // Per-session NV12 staging texture (CPU ByteBuffer mode only) & encoder NV12 input pool.
        ComPtr<ID3D11Texture2D> cpu_nv12_staging;
        uint32_t cpu_nv12_w = 0u;
        uint32_t cpu_nv12_h = 0u;

        std::array<ComPtr<ID3D11Texture2D>, kEncNv12PoolSize> enc_nv12_pool{};
        uint32_t enc_nv12_w = 0u;
        uint32_t enc_nv12_h = 0u;

        // Fallback GPU NV12 texture if a decoder ever outputs a CPU IMFMediaBuffer.
        ComPtr<ID3D11Texture2D> dec_nv12_upload;
        uint32_t dec_nv12_w = 0u;
        uint32_t dec_nv12_h = 0u;

        uint32_t owned_surfaces = 0u;
        std::mutex session_mutex;

        void release_surfaces(
            std::atomic<uint32_t>& total_surfaces,
            IVideoColorBufferImporter* angle_backend) noexcept {
            if (shared_rgba_nt != nullptr) {
                if (angle_backend != nullptr) {
                    angle_backend->evict_video_shared_handle(shared_rgba_nt);
                }
                CloseHandle(shared_rgba_nt);
                shared_rgba_nt = nullptr;
            }
            shared_rgba_km.Reset();
            shared_rgba_tex.Reset();
            cpu_nv12_staging.Reset();
            dec_nv12_upload.Reset();
            for (auto& t : enc_nv12_pool) {
                t.Reset();
            }
            vp.Reset();
            vp_enum.Reset();
            shared_rgba_w = 0u;
            shared_rgba_h = 0u;
            cpu_nv12_w = 0u;
            cpu_nv12_h = 0u;
            enc_nv12_w = 0u;
            enc_nv12_h = 0u;
            dec_nv12_w = 0u;
            dec_nv12_h = 0u;
            if (owned_surfaces > 0u) {
                total_surfaces.fetch_sub(owned_surfaces, std::memory_order_acq_rel);
                owned_surfaces = 0u;
            }
        }

        void destroy(
            std::atomic<uint32_t>& total_surfaces,
            IVideoColorBufferImporter* angle_backend) noexcept {
            if (async_pump) {
                async_pump->stop();
            }
            if (mft) {
                (void)mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0u);
                shutdown_mft(mft.Get());
                mft.Reset();
            }
            async_pump.Reset();
            release_surfaces(total_surfaces, angle_backend);
        }
    };

    IVideoColorBufferImporter* angle_backend = nullptr;
    MfApi mf{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoContext1> video_context1;
    ComPtr<IMFDXGIDeviceManager> dxgi_mgr;
    UINT reset_token = 0u;
    uint32_t supported_mask = 0u;
    std::vector<GUID> d3d11_decoder_profiles;

    mutable std::mutex mutex;
    mutable std::mutex d3d_mutex;
    bool shutting_down = false;
    std::unordered_map<uint32_t, std::shared_ptr<Session>> sessions;
    std::atomic<uint32_t> live_sessions_count{0u};
    std::atomic<uint32_t> live_surfaces_count{0u};

    [[nodiscard]] std::shared_ptr<Session> find_session(uint32_t session_id) const noexcept {
        std::lock_guard lock(mutex);
        const auto it = sessions.find(session_id);
        return (it != sessions.end()) ? it->second : nullptr;
    }

    [[nodiscard]] bool activate_codec_mft(
        uint32_t codec_id,
        ComPtr<IMFTransform>& out_mft,
        bool& out_is_async) noexcept {
        out_mft.Reset();
        out_is_async = false;
        const GUID subtype = subtype_for_codec(codec_id);
        if (subtype == GUID_NULL) {
            return false;
        }
        const bool is_enc = qiv::video::is_encoder_codec(codec_id);
        const GUID category = is_enc ? MFT_CATEGORY_VIDEO_ENCODER : MFT_CATEGORY_VIDEO_DECODER;
        const UINT32 flags = is_enc
            ? (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER)
            : (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SYNCMFT |
               MFT_ENUM_FLAG_SORTANDFILTER);

        MFT_REGISTER_TYPE_INFO type_info{};
        type_info.guidMajorType = MFMediaType_Video;
        type_info.guidSubtype = subtype;

        IMFActivate** activates = nullptr;
        UINT32 count = 0u;
        const HRESULT enum_hr = mf.mft_enum_ex(
            category,
            flags,
            is_enc ? nullptr : &type_info,
            is_enc ? &type_info : nullptr,
            &activates,
            &count);
        if (FAILED(enum_hr) || activates == nullptr || count == 0u) {
            if (activates != nullptr) {
                CoTaskMemFree(activates);
            }
            return false;
        }

        bool found = false;
        for (UINT32 i = 0u; i < count && !found; ++i) {
            IMFActivate* act = activates[i];
            if (act == nullptr) {
                continue;
            }
            UINT32 mft_flags = 0u;
            (void)act->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &mft_flags);
            const bool is_hw_mft = (mft_flags & MFT_ENUM_FLAG_HARDWARE) != 0u;
            if (is_enc && !is_hw_mft) {
                continue;
            }

            ComPtr<IMFTransform> cand;
            if (FAILED(act->ActivateObject(IID_PPV_ARGS(&cand))) || !cand) {
                continue;
            }

            ComPtr<IMFAttributes> attrs;
            (void)cand->GetAttributes(&attrs);
            UINT32 d3d11_aware = 0u;
            UINT32 async_flag = 0u;
            if (attrs) {
                (void)attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware);
                (void)attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag);
            }

            if (!is_hw_mft && d3d11_aware == 0u) {
                shutdown_mft(cand.Get());
                continue;
            }
            if (async_flag != 0u && attrs) {
                if (FAILED(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) {
                    shutdown_mft(cand.Get());
                    continue;
                }
            }
            const HRESULT mgr_hr = cand->ProcessMessage(
                MFT_MESSAGE_SET_D3D_MANAGER,
                reinterpret_cast<ULONG_PTR>(dxgi_mgr.Get()));
            if (FAILED(mgr_hr)) {
                shutdown_mft(cand.Get());
                continue;
            }
            out_mft = std::move(cand);
            out_is_async = (async_flag != 0u);
            found = true;
        }

        for (UINT32 i = 0u; i < count; ++i) {
            if (activates[i] != nullptr) {
                activates[i]->Release();
            }
        }
        CoTaskMemFree(activates);
        return found;
    }

    void probe_supported_codecs() noexcept {
        d3d11_decoder_profiles.clear();
        if (video_device) {
            const UINT profile_count = video_device->GetVideoDecoderProfileCount();
            d3d11_decoder_profiles.reserve(std::min<UINT>(profile_count, 256u));
            for (UINT i = 0u; i < profile_count && i < 256u; ++i) {
                GUID prof{};
                if (SUCCEEDED(video_device->GetVideoDecoderProfile(i, &prof))) {
                    d3d11_decoder_profiles.push_back(prof);
                }
            }
        }
        supported_mask = 0u;
        for (uint32_t cid = 0u; cid < QIV_VIDEO_CODEC_COUNT; ++cid) {
            if (!qiv::video::is_encoder_codec(cid) &&
                !MfD3D11VideoBackend::codec_has_d3d11_decoder_profile(cid, d3d11_decoder_profiles)) {
                continue;
            }
            ComPtr<IMFTransform> probe_mft;
            bool is_async = false;
            if (activate_codec_mft(cid, probe_mft, is_async)) {
                supported_mask |= qiv::video::codec_bit(cid);
                shutdown_mft(probe_mft.Get());
            }
        }
    }

    [[nodiscard]] bool ensure_video_processor(
        Session& s,
        uint32_t src_w,
        uint32_t src_h,
        uint32_t dst_w,
        uint32_t dst_h) noexcept {
        if (s.vp && s.vp_src_w == src_w && s.vp_src_h == src_h &&
            s.vp_dst_w == dst_w && s.vp_dst_h == dst_h) {
            return true;
        }
        s.vp.Reset();
        s.vp_enum.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate = {std::max(1u, s.fps), 1u};
        desc.InputWidth = src_w;
        desc.InputHeight = src_h;
        desc.OutputFrameRate = {std::max(1u, s.fps), 1u};
        desc.OutputWidth = dst_w;
        desc.OutputHeight = dst_h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(video_device->CreateVideoProcessorEnumerator(&desc, &s.vp_enum)) || !s.vp_enum) {
            return false;
        }
        if (FAILED(video_device->CreateVideoProcessor(s.vp_enum.Get(), 0u, &s.vp)) || !s.vp) {
            s.vp_enum.Reset();
            return false;
        }
        s.vp_src_w = src_w;
        s.vp_src_h = src_h;
        s.vp_dst_w = dst_w;
        s.vp_dst_h = dst_h;
        return true;
    }

    [[nodiscard]] bool ensure_shared_rgba_texture(Session& s, uint32_t w, uint32_t h) noexcept {
        if (s.shared_rgba_tex && s.shared_rgba_nt != nullptr &&
            s.shared_rgba_w == w && s.shared_rgba_h == h) {
            return true;
        }
        if (s.shared_rgba_nt != nullptr) {
            if (angle_backend != nullptr) {
                angle_backend->evict_video_shared_handle(s.shared_rgba_nt);
            }
            CloseHandle(s.shared_rgba_nt);
            s.shared_rgba_nt = nullptr;
        }
        if (s.shared_rgba_tex) {
            s.shared_rgba_km.Reset();
            s.shared_rgba_tex.Reset();
            if (s.owned_surfaces > 0u) {
                --s.owned_surfaces;
                live_surfaces_count.fetch_sub(1u, std::memory_order_acq_rel);
            }
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc = {1u, 0u};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &tex)) || !tex) {
            return false;
        }
        ComPtr<IDXGIKeyedMutex> km;
        ComPtr<IDXGIResource1> res1;
        if (FAILED(tex.As(&km)) || FAILED(tex.As(&res1)) || !km || !res1) {
            return false;
        }
        HANDLE nt = nullptr;
        if (FAILED(res1->CreateSharedHandle(
                nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt)) ||
            nt == nullptr) {
            return false;
        }
        s.shared_rgba_tex = std::move(tex);
        s.shared_rgba_km = std::move(km);
        s.shared_rgba_nt = nt;
        s.shared_rgba_w = w;
        s.shared_rgba_h = h;
        ++s.owned_surfaces;
        live_surfaces_count.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    }

    [[nodiscard]] bool ensure_enc_nv12_pool(Session& s, uint32_t w, uint32_t h) noexcept {
        if (s.enc_nv12_pool[0] && s.enc_nv12_w == w && s.enc_nv12_h == h) {
            return true;
        }
        for (auto& t : s.enc_nv12_pool) {
            if (t) {
                t.Reset();
                if (s.owned_surfaces > 0u) {
                    --s.owned_surfaces;
                    live_surfaces_count.fetch_sub(1u, std::memory_order_acq_rel);
                }
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc = {1u, 0u};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (auto& slot : s.enc_nv12_pool) {
            if (FAILED(device->CreateTexture2D(&td, nullptr, &slot)) || !slot) {
                return false;
            }
            ++s.owned_surfaces;
            live_surfaces_count.fetch_add(1u, std::memory_order_acq_rel);
        }
        s.enc_nv12_w = w;
        s.enc_nv12_h = h;
        return true;
    }

    [[nodiscard]] bool ensure_cpu_nv12_staging(Session& s, uint32_t w, uint32_t h) noexcept {
        if (s.cpu_nv12_staging && s.cpu_nv12_w == w && s.cpu_nv12_h == h) {
            return true;
        }
        if (s.cpu_nv12_staging) {
            s.cpu_nv12_staging.Reset();
            if (s.owned_surfaces > 0u) {
                --s.owned_surfaces;
                live_surfaces_count.fetch_sub(1u, std::memory_order_acq_rel);
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc = {1u, 0u};
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0u;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &s.cpu_nv12_staging)) || !s.cpu_nv12_staging) {
            return false;
        }
        s.cpu_nv12_w = w;
        s.cpu_nv12_h = h;
        ++s.owned_surfaces;
        live_surfaces_count.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    }

    void update_decoder_geometry(Session& s, IMFMediaType* mt) noexcept {
        if (mt == nullptr) {
            return;
        }
        UINT32 fw = 0u;
        UINT32 fh = 0u;
        if (SUCCEEDED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &fw, &fh)) && fw > 0u && fh > 0u) {
            s.coded_width = fw;
            s.coded_height = fh;
        }
        MFVideoArea area{};
        UINT32 got_bytes = 0u;
        qiv::video::VideoCropRect crop{};
        if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &got_bytes)) &&
            got_bytes == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
            crop = qiv::video::clamp_video_crop_rect(
                s.coded_width, s.coded_height,
                static_cast<int64_t>(area.OffsetX.value),
                static_cast<int64_t>(area.OffsetY.value),
                static_cast<int64_t>(area.Area.cx),
                static_cast<int64_t>(area.Area.cy));
        } else if (SUCCEEDED(mt->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &got_bytes)) &&
                   got_bytes == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
            crop = qiv::video::clamp_video_crop_rect(
                s.coded_width, s.coded_height,
                static_cast<int64_t>(area.OffsetX.value),
                static_cast<int64_t>(area.OffsetY.value),
                static_cast<int64_t>(area.Area.cx),
                static_cast<int64_t>(area.Area.cy));
        } else {
            crop = qiv::video::clamp_video_crop_rect(
                s.coded_width, s.coded_height,
                0, 0,
                static_cast<int64_t>(s.width > 0u ? s.width : s.coded_width),
                static_cast<int64_t>(s.height > 0u ? s.height : s.coded_height));
        }
        s.crop_left = crop.left;
        s.crop_top = crop.top;
        s.crop_right = crop.right;
        s.crop_bottom = crop.bottom;
        UINT32 yuv_mtx = 0u;
        if (SUCCEEDED(mt->GetUINT32(MF_MT_YUV_MATRIX, &yuv_mtx))) {
            uint32_t ca = QIV_VIDEO_COLOR_BT709;
            if (yuv_mtx == MFVideoTransferMatrix_BT601) {
                ca = QIV_VIDEO_COLOR_BT601;
            } else if (yuv_mtx == MFVideoTransferMatrix_BT2020_10 || yuv_mtx == MFVideoTransferMatrix_BT2020_12) {
                ca = QIV_VIDEO_COLOR_BT2020;
            }
            UINT32 nom = 0u;
            if (SUCCEEDED(mt->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &nom)) && nom == MFNominalRange_0_255) {
                ca |= QIV_VIDEO_COLOR_FULL_RANGE;
            }
            s.color_aspect = ca;
        }
    }

    [[nodiscard]] bool renegotiate_decoder_nv12_output(Session& s) noexcept {
        for (DWORD idx = 0u; idx < 32u; ++idx) {
            ComPtr<IMFMediaType> out_mt;
            const HRESULT hr = s.mft->GetOutputAvailableType(0u, idx, &out_mt);
            if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !out_mt) {
                break;
            }
            GUID sub{};
            if (SUCCEEDED(out_mt->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
                if (SUCCEEDED(s.mft->SetOutputType(0u, out_mt.Get(), 0u))) {
                    update_decoder_geometry(s, out_mt.Get());
                    MFT_OUTPUT_STREAM_INFO osi{};
                    if (SUCCEEDED(s.mft->GetOutputStreamInfo(0u, &osi))) {
                        s.output_provides_samples =
                            (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                            MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0u;
                        s.output_min_bytes = osi.cbSize;
                    }
                    s.format_changed_pending = true;
                    return true;
                }
            }
        }
        return false;
    }

    [[nodiscard]] bool configure_decoder_mft(Session& s) noexcept {
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(s.mft->GetAttributes(&attrs)) && attrs) {
            (void)attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        ComPtr<ICodecAPI> codec_api;
        if (SUCCEEDED(s.mft.As(&codec_api)) && codec_api) {
            VARIANT v{};
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            (void)codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        }

        ComPtr<IMFMediaType> in_mt;
        if (FAILED(mf.create_media_type(&in_mt)) || !in_mt) {
            return false;
        }
        if (FAILED(in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(in_mt->SetGUID(MF_MT_SUBTYPE, subtype_for_codec(s.codec_id))) ||
            FAILED(MFSetAttributeSize(in_mt.Get(), MF_MT_FRAME_SIZE, s.width, s.height)) ||
            FAILED(MFSetAttributeRatio(in_mt.Get(), MF_MT_FRAME_RATE, std::max(1u, s.fps), 1u)) ||
            FAILED(in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) {
            return false;
        }
        if (FAILED(s.mft->SetInputType(0u, in_mt.Get(), 0u))) {
            return false;
        }
        if (!renegotiate_decoder_nv12_output(s)) {
            return false;
        }
        s.format_changed_pending = false;

        if (s.is_async) {
            ComPtr<IMFMediaEventGenerator> gen;
            if (FAILED(s.mft.As(&gen)) || !gen) {
                return false;
            }
            auto* pump = new (std::nothrow) AsyncMftEventPump(gen.Get());
            if (pump == nullptr) {
                return false;
            }
            s.async_pump.Attach(pump);
            if (!s.async_pump->start()) {
                s.async_pump.Reset();
                return false;
            }
        }
        (void)s.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0u);
        (void)s.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0u);
        return true;
    }

    [[nodiscard]] bool configure_encoder_mft(Session& s) noexcept {
        ComPtr<IMFMediaType> out_mt;
        if (FAILED(mf.create_media_type(&out_mt)) || !out_mt) {
            return false;
        }
        const uint32_t fps = std::clamp(s.fps == 0u ? 30u : s.fps, 1u, 240u);
        const uint32_t bitrate = std::clamp(s.bitrate_bps == 0u ? 4'000'000u : s.bitrate_bps, 64'000u, 100'000'000u);
        const bool is_hevc = (s.codec_id == QIV_VIDEO_CODEC_ID_HEVC_ENC);
        if (FAILED(out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(out_mt->SetGUID(MF_MT_SUBTYPE, subtype_for_codec(s.codec_id))) ||
            FAILED(MFSetAttributeSize(out_mt.Get(), MF_MT_FRAME_SIZE, s.width, s.height)) ||
            FAILED(MFSetAttributeRatio(out_mt.Get(), MF_MT_FRAME_RATE, fps, 1u)) ||
            FAILED(out_mt->SetUINT32(MF_MT_AVG_BITRATE, bitrate)) ||
            FAILED(out_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) {
            return false;
        }
        (void)out_mt->SetUINT32(
            MF_MT_MPEG2_PROFILE,
            is_hevc ? static_cast<UINT32>(eAVEncH265VProfile_Main_420_8)
                    : static_cast<UINT32>(eAVEncH264VProfile_Main));
        if (FAILED(s.mft->SetOutputType(0u, out_mt.Get(), 0u))) {
            return false;
        }

        ComPtr<IMFMediaType> in_mt;
        if (FAILED(mf.create_media_type(&in_mt)) || !in_mt) {
            return false;
        }
        if (FAILED(in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)) ||
            FAILED(MFSetAttributeSize(in_mt.Get(), MF_MT_FRAME_SIZE, s.width, s.height)) ||
            FAILED(MFSetAttributeRatio(in_mt.Get(), MF_MT_FRAME_RATE, fps, 1u)) ||
            FAILED(in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive))) {
            return false;
        }
        if (FAILED(s.mft->SetInputType(0u, in_mt.Get(), 0u))) {
            return false;
        }

        ComPtr<ICodecAPI> codec_api;
        if (SUCCEEDED(s.mft.As(&codec_api)) && codec_api) {
            VARIANT v_bool{};
            v_bool.vt = VT_BOOL;
            v_bool.boolVal = VARIANT_TRUE;
            (void)codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v_bool);

            VARIANT v_u32{};
            v_u32.vt = VT_UI4;
            v_u32.ulVal = 0u;
            (void)codec_api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v_u32);

            v_u32.ulVal = std::max(1u, s.intra_period == 0u ? fps : s.intra_period);
            (void)codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v_u32);

            v_u32.ulVal = bitrate;
            (void)codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v_u32);
        }

        MFT_OUTPUT_STREAM_INFO osi{};
        if (SUCCEEDED(s.mft->GetOutputStreamInfo(0u, &osi))) {
            s.output_provides_samples =
                (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0u;
            s.output_min_bytes = osi.cbSize;
        }

        // Cache sequence header blob if the encoder exposes it on the output media type.
        ComPtr<IMFMediaType> cur_out;
        if (SUCCEEDED(s.mft->GetOutputCurrentType(0u, &cur_out)) && cur_out) {
            UINT32 hdr_len = 0u;
            if (SUCCEEDED(cur_out->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &hdr_len)) &&
                hdr_len > 0u && hdr_len <= 4096u) {
                s.cached_csd.resize(hdr_len);
                if (FAILED(cur_out->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, s.cached_csd.data(), hdr_len, &hdr_len))) {
                    s.cached_csd.clear();
                }
            }
        }

        if (s.is_async) {
            ComPtr<IMFMediaEventGenerator> gen;
            if (FAILED(s.mft.As(&gen)) || !gen) {
                return false;
            }
            auto* pump = new (std::nothrow) AsyncMftEventPump(gen.Get());
            if (pump == nullptr) {
                return false;
            }
            s.async_pump.Attach(pump);
            if (!s.async_pump->start()) {
                s.async_pump.Reset();
                return false;
            }
        }
        (void)s.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0u);
        (void)s.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0u);
        return true;
    }

    [[nodiscard]] int32_t deliver_decoded_sample(
        Session& s,
        IMFSample* sample,
        const VideoSubmitRequest& req,
        VideoSubmitResult& out) noexcept {
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) {
            return QIV_VIDEO_STATUS_EIO;
        }

        LONGLONG sample_time_100ns = 0;
        if (SUCCEEDED(sample->GetSampleTime(&sample_time_100ns)) && sample_time_100ns >= 0) {
            out.pts_us = static_cast<uint64_t>(sample_time_100ns / 10LL);
        } else {
            out.pts_us = req.pts_us;
        }

        ComPtr<ID3D11Texture2D> nv12_tex;
        UINT subresource_idx = 0u;
        ComPtr<IMFDXGIBuffer> dxgi_buf;
        if (SUCCEEDED(buf.As(&dxgi_buf)) && dxgi_buf) {
            if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&nv12_tex))) && nv12_tex) {
                (void)dxgi_buf->GetSubresourceIndex(&subresource_idx);
            }
        }

        // Rare fallback if a decoder emits a system-memory NV12 buffer: respect IMF2DBuffer stride
        // and clamp crop bounds before copying or uploading to a private D3D11 NV12 texture.
        if (!nv12_tex) {
            const uint32_t tw = s.coded_width > 0u ? s.coded_width : s.width;
            const uint32_t th = s.coded_height > 0u ? s.coded_height : s.height;
            const uint32_t expected_nv12 = qiv::video::compute_nv12_size(tw, th);
            if (expected_nv12 == 0u) {
                return QIV_VIDEO_STATUS_EIO;
            }
            const auto cpu_crop = qiv::video::clamp_video_crop_rect(
                tw, th,
                static_cast<int64_t>(s.crop_left),
                static_cast<int64_t>(s.crop_top),
                static_cast<int64_t>(s.crop_right > s.crop_left ? (s.crop_right - s.crop_left) : tw),
                static_cast<int64_t>(s.crop_bottom > s.crop_top ? (s.crop_bottom - s.crop_top) : th));
            if (cpu_crop.right <= cpu_crop.left || cpu_crop.bottom <= cpu_crop.top) {
                return QIV_VIDEO_STATUS_EIO;
            }

            ComPtr<IMF2DBuffer> buf2d;
            BYTE* src_ptr = nullptr;
            uint32_t src_pitch = tw;
            size_t total_src_bytes = 0u;
            bool locked_2d = false;
            if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
                LONG pitch = 0;
                if (SUCCEEDED(buf2d->Lock2D(&src_ptr, &pitch)) && src_ptr != nullptr &&
                    pitch >= static_cast<LONG>(tw)) {
                    src_pitch = static_cast<uint32_t>(pitch);
                    total_src_bytes =
                        static_cast<size_t>(src_pitch) * (static_cast<size_t>(th) + static_cast<size_t>(th) / 2u);
                    locked_2d = true;
                } else if (src_ptr != nullptr) {
                    (void)buf2d->Unlock2D();
                    src_ptr = nullptr;
                }
            }
            if (!locked_2d) {
                DWORD cur_len = 0u;
                if (FAILED(buf->Lock(&src_ptr, nullptr, &cur_len)) || src_ptr == nullptr ||
                    cur_len < expected_nv12) {
                    if (src_ptr != nullptr) {
                        (void)buf->Unlock();
                    }
                    return QIV_VIDEO_STATUS_EIO;
                }
                src_pitch = tw;
                total_src_bytes = static_cast<size_t>(cur_len);
            }
            auto unlock_cpu_buf = [&]() noexcept {
                if (locked_2d) {
                    (void)buf2d->Unlock2D();
                } else {
                    (void)buf->Unlock();
                }
            };

            if ((req.flags & QIV_VIDEO_FLAG_CPU_YUV_OUT) != 0u) {
                const size_t y_plane_bytes = static_cast<size_t>(src_pitch) * th;
                if (y_plane_bytes > total_src_bytes) {
                    unlock_cpu_buf();
                    return QIV_VIDEO_STATUS_EIO;
                }
                uint32_t copied_bytes = 0u;
                const bool copied = qiv::video::copy_strided_nv12_crop(
                    std::span<const uint8_t>(src_ptr, y_plane_bytes), src_pitch,
                    std::span<const uint8_t>(src_ptr + y_plane_bytes, total_src_bytes - y_plane_bytes), src_pitch,
                    tw, th, cpu_crop.left, cpu_crop.top, cpu_crop.right, cpu_crop.bottom,
                    req.out_buffer, copied_bytes);
                unlock_cpu_buf();
                if (!copied) {
                    return QIV_VIDEO_STATUS_EINVAL;
                }
                out.coded_width = tw;
                out.coded_height = th;
                out.crop_left = cpu_crop.left;
                out.crop_top = cpu_crop.top;
                out.crop_right = cpu_crop.right;
                out.crop_bottom = cpu_crop.bottom;
                out.color_aspect = s.color_aspect;
                if (s.format_changed_pending) {
                    out.out_flags |= QIV_VIDEO_FLAG_FORMAT_CHANGED;
                    s.format_changed_pending = false;
                }
                out.out_bytes = copied_bytes;
                out.out_flags |= QIV_VIDEO_FLAG_OUTPUT_READY;
                return QIV_VIDEO_STATUS_OK;
            }
            if (!s.dec_nv12_upload || s.dec_nv12_w != tw || s.dec_nv12_h != th) {
                if (s.dec_nv12_upload) {
                    s.dec_nv12_upload.Reset();
                    if (s.owned_surfaces > 0u) {
                        --s.owned_surfaces;
                        live_surfaces_count.fetch_sub(1u, std::memory_order_acq_rel);
                    }
                }
                D3D11_TEXTURE2D_DESC ud{};
                ud.Width = tw;
                ud.Height = th;
                ud.MipLevels = 1u;
                ud.ArraySize = 1u;
                ud.Format = DXGI_FORMAT_NV12;
                ud.SampleDesc = {1u, 0u};
                ud.Usage = D3D11_USAGE_DEFAULT;
                ud.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(device->CreateTexture2D(&ud, nullptr, &s.dec_nv12_upload)) || !s.dec_nv12_upload) {
                    unlock_cpu_buf();
                    return QIV_VIDEO_STATUS_EIO;
                }
                s.dec_nv12_w = tw;
                s.dec_nv12_h = th;
                ++s.owned_surfaces;
                live_surfaces_count.fetch_add(1u, std::memory_order_acq_rel);
            }
            {
                std::lock_guard d3d_lock(d3d_mutex);
                context->UpdateSubresource(s.dec_nv12_upload.Get(), 0u, nullptr, src_ptr, src_pitch, 0u);
            }
            unlock_cpu_buf();
            nv12_tex = s.dec_nv12_upload;
            subresource_idx = 0u;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        nv12_tex->GetDesc(&src_desc);
        const auto crop = qiv::video::clamp_video_crop_rect(
            src_desc.Width, src_desc.Height,
            static_cast<int64_t>(s.crop_left),
            static_cast<int64_t>(s.crop_top),
            static_cast<int64_t>(s.crop_right > s.crop_left ? (s.crop_right - s.crop_left) : src_desc.Width),
            static_cast<int64_t>(s.crop_bottom > s.crop_top ? (s.crop_bottom - s.crop_top) : src_desc.Height));
        const uint32_t crop_l = crop.left;
        const uint32_t crop_t = crop.top;
        const uint32_t crop_r = crop.right;
        const uint32_t crop_b = crop.bottom;
        const uint32_t crop_w = crop_r - crop_l;
        const uint32_t crop_h = crop_b - crop_t;
        if (crop_w < QIV_VIDEO_MIN_DIM || crop_h < QIV_VIDEO_MIN_DIM) {
            return QIV_VIDEO_STATUS_EIO;
        }

        out.coded_width = src_desc.Width;
        out.coded_height = src_desc.Height;
        out.crop_left = crop.left;
        out.crop_top = crop.top;
        out.crop_right = crop.right;
        out.crop_bottom = crop.bottom;
        out.color_aspect = s.color_aspect;
        if (s.format_changed_pending) {
            out.out_flags |= QIV_VIDEO_FLAG_FORMAT_CHANGED;
            s.format_changed_pending = false;
        }

        // Mode A: Explicit CPU ByteBuffer NV12 output (private video_device_ staging; never touches AngleBackend).
        if ((req.flags & QIV_VIDEO_FLAG_CPU_YUV_OUT) != 0u) {
            const uint32_t out_nv12 = qiv::video::compute_nv12_size(crop_w, crop_h);
            if (out_nv12 == 0u || req.out_buffer.size() < out_nv12) {
                return QIV_VIDEO_STATUS_EINVAL;
            }
            if (!ensure_cpu_nv12_staging(s, src_desc.Width, src_desc.Height)) {
                return QIV_VIDEO_STATUS_EIO;
            }
            std::lock_guard d3d_lock(d3d_mutex);
            context->CopySubresourceRegion(
                s.cpu_nv12_staging.Get(), 0u, 0u, 0u, 0u, nv12_tex.Get(), subresource_idx, nullptr);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context->Map(s.cpu_nv12_staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
                return QIV_VIDEO_STATUS_EIO;
            }
            const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
            const size_t y_bytes = static_cast<size_t>(src_desc.Height) * mapped.RowPitch;
            const size_t uv_bytes = (static_cast<size_t>(src_desc.Height) / 2u) * mapped.RowPitch;
            uint32_t copied_bytes = 0u;
            const bool copied = qiv::video::copy_strided_nv12_crop(
                std::span<const uint8_t>(src_base, y_bytes), mapped.RowPitch,
                std::span<const uint8_t>(src_base + y_bytes, uv_bytes), mapped.RowPitch,
                src_desc.Width, src_desc.Height, crop_l, crop_t, crop_r, crop_b,
                req.out_buffer, copied_bytes);
            context->Unmap(s.cpu_nv12_staging.Get(), 0u);
            if (!copied) {
                return QIV_VIDEO_STATUS_EINVAL;
            }
            out.out_bytes = copied_bytes;
            out.out_flags |= QIV_VIDEO_FLAG_OUTPUT_READY;
            return QIV_VIDEO_STATUS_OK;
        }

        // Mode B: Zero-CPU-readback GPU Surface decode -> ID3D11VideoProcessor NV12->RGBA -> AngleBackend ColorBuffer.
        if (angle_backend == nullptr || req.color_buffer_id == 0u) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
        ColorBufferToken tok{};
        tok.bytes = req.cb_token;
        if (const auto auth = angle_backend->authorize_color_buffer(req.color_buffer_id, tok);
            auth != ColorBufferAuthResult::Ok) {
            return (auth == ColorBufferAuthResult::AccessDenied) ? QIV_VIDEO_STATUS_EACCES : QIV_VIDEO_STATUS_ENOENT;
        }

        if (!ensure_video_processor(s, src_desc.Width, src_desc.Height, crop_w, crop_h) ||
            !ensure_shared_rgba_texture(s, crop_w, crop_h)) {
            return QIV_VIDEO_STATUS_EIO;
        }

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC piv_desc{};
        piv_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        piv_desc.Texture2D.MipSlice = 0u;
        piv_desc.Texture2D.ArraySlice = subresource_idx;
        ComPtr<ID3D11VideoProcessorInputView> piv;
        if (FAILED(video_device->CreateVideoProcessorInputView(
                nv12_tex.Get(), s.vp_enum.Get(), &piv_desc, &piv)) || !piv) {
            return QIV_VIDEO_STATUS_EIO;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC pov_desc{};
        pov_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        pov_desc.Texture2D.MipSlice = 0u;
        ComPtr<ID3D11VideoProcessorOutputView> pov;
        if (FAILED(video_device->CreateVideoProcessorOutputView(
                s.shared_rgba_tex.Get(), s.vp_enum.Get(), &pov_desc, &pov)) || !pov) {
            return QIV_VIDEO_STATUS_EIO;
        }

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.Usage = 0u;
        in_cs.RGB_Range = 0u;
        in_cs.YCbCr_Matrix = ((s.color_aspect & 0xFFu) == QIV_VIDEO_COLOR_BT601) ? 0u : 1u;
        in_cs.YCbCr_xvYCC = 0u;
        in_cs.Nominal_Range = ((s.color_aspect & QIV_VIDEO_COLOR_FULL_RANGE) != 0u) ? 2u : 1u;

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.RGB_Range = 0u; // Full RGB 0..255

        RECT src_rect{
            static_cast<LONG>(crop_l), static_cast<LONG>(crop_t),
            static_cast<LONG>(crop_r), static_cast<LONG>(crop_b)};
        RECT dst_rect{0, 0, static_cast<LONG>(crop_w), static_cast<LONG>(crop_h)};

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = piv.Get();

        const HRESULT acq_hr = s.shared_rgba_km->AcquireSync(0u, 1000u);
        if (acq_hr != S_OK) {
            if (MfD3D11VideoBackend::should_release_keyed_mutex_on_error(acq_hr)) {
                (void)s.shared_rgba_km->ReleaseSync(0u);
            }
            return QIV_VIDEO_STATUS_EIO;
        }
        HRESULT blt_hr = E_FAIL;
        {
            std::lock_guard d3d_lock(d3d_mutex);
            if (video_context1) {
                video_context1->VideoProcessorSetStreamColorSpace1(
                    s.vp.Get(), 0u, MfD3D11VideoBackend::select_dxgi_ycbcr_color_space(s.color_aspect));
                video_context1->VideoProcessorSetOutputColorSpace1(
                    s.vp.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            } else {
                video_context->VideoProcessorSetStreamColorSpace(s.vp.Get(), 0u, &in_cs);
                video_context->VideoProcessorSetOutputColorSpace(s.vp.Get(), &out_cs);
            }
            video_context->VideoProcessorSetStreamSourceRect(s.vp.Get(), 0u, TRUE, &src_rect);
            video_context->VideoProcessorSetStreamDestRect(s.vp.Get(), 0u, TRUE, &dst_rect);
            video_context->VideoProcessorSetOutputTargetRect(s.vp.Get(), TRUE, &dst_rect);
            blt_hr = video_context->VideoProcessorBlt(s.vp.Get(), pov.Get(), 0u, 1u, &stream);
            context->Flush();
        }
        const HRESULT rel_hr = s.shared_rgba_km->ReleaseSync(0u);
        if (FAILED(blt_hr) || rel_hr != S_OK) {
            return QIV_VIDEO_STATUS_EIO;
        }

        const ColorBufferAuthResult copy_res = angle_backend->copy_video_shared_to_color_buffer(
            req.color_buffer_id, tok, s.shared_rgba_nt, crop_w, crop_h);
        if (copy_res != ColorBufferAuthResult::Ok) {
            return (copy_res == ColorBufferAuthResult::AccessDenied)
                ? QIV_VIDEO_STATUS_EACCES
                : QIV_VIDEO_STATUS_ENOENT;
        }
        out.out_flags |= QIV_VIDEO_FLAG_OUTPUT_READY;
        return QIV_VIDEO_STATUS_OK;
    }

    [[nodiscard]] int32_t pull_decoder_output(
        Session& s,
        const VideoSubmitRequest& req,
        VideoSubmitResult& out) noexcept {
        for (int attempt = 0; attempt < 4; ++attempt) {
            MFT_OUTPUT_DATA_BUFFER od{};
            od.dwStreamID = 0u;
            ComPtr<IMFSample> provided_sample;
            if (!s.output_provides_samples) {
                if (FAILED(mf.create_sample(&provided_sample)) || !provided_sample) {
                    return QIV_VIDEO_STATUS_EIO;
                }
                ComPtr<IMFMediaBuffer> mb;
                const DWORD alloc_sz = std::max<DWORD>(
                    s.output_min_bytes,
                    qiv::video::compute_nv12_size(
                        s.coded_width > 0u ? s.coded_width : s.width,
                        s.coded_height > 0u ? s.coded_height : s.height));
                if (FAILED(mf.create_memory_buffer(std::max<DWORD>(alloc_sz, 4096u), &mb)) || !mb) {
                    return QIV_VIDEO_STATUS_EIO;
                }
                (void)provided_sample->AddBuffer(mb.Get());
                od.pSample = provided_sample.Get();
            }

            DWORD status = 0u;
            const HRESULT hr = s.mft->ProcessOutput(0u, 1u, &od, &status);
            ComPtr<IMFCollection> events;
            if (od.pEvents != nullptr) {
                events.Attach(od.pEvents);
            }
            ComPtr<IMFSample> out_sample;
            if (s.output_provides_samples && od.pSample != nullptr) {
                out_sample.Attach(od.pSample);
            } else {
                out_sample = provided_sample;
            }

            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!renegotiate_decoder_nv12_output(s)) {
                    return QIV_VIDEO_STATUS_EIO;
                }
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                return QIV_VIDEO_STATUS_OK;
            }
            if (FAILED(hr) || !out_sample) {
                return QIV_VIDEO_STATUS_EIO;
            }
            return deliver_decoded_sample(s, out_sample.Get(), req, out);
        }
        return QIV_VIDEO_STATUS_OK;
    }

    [[nodiscard]] int32_t pull_encoder_output(
        Session& s,
        const VideoSubmitRequest& req,
        VideoSubmitResult& out) noexcept {
        for (int attempt = 0; attempt < 3; ++attempt) {
            MFT_OUTPUT_DATA_BUFFER od{};
            od.dwStreamID = 0u;
            ComPtr<IMFSample> provided_sample;
            if (!s.output_provides_samples) {
                if (FAILED(mf.create_sample(&provided_sample)) || !provided_sample) {
                    return QIV_VIDEO_STATUS_EIO;
                }
                ComPtr<IMFMediaBuffer> mb;
                const DWORD cap = std::max<DWORD>(
                    s.output_min_bytes,
                    static_cast<DWORD>(std::min<size_t>(req.out_buffer.size(), QIV_VIDEO_MAX_COMPRESSED_BYTES)));
                if (FAILED(mf.create_memory_buffer(std::max<DWORD>(cap, 65536u), &mb)) || !mb) {
                    return QIV_VIDEO_STATUS_EIO;
                }
                (void)provided_sample->AddBuffer(mb.Get());
                od.pSample = provided_sample.Get();
            }

            DWORD status = 0u;
            const HRESULT hr = s.mft->ProcessOutput(0u, 1u, &od, &status);
            ComPtr<IMFCollection> events;
            if (od.pEvents != nullptr) {
                events.Attach(od.pEvents);
            }
            ComPtr<IMFSample> out_sample;
            if (s.output_provides_samples && od.pSample != nullptr) {
                out_sample.Attach(od.pSample);
            } else {
                out_sample = provided_sample;
            }

            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ComPtr<IMFMediaType> new_mt;
                if (SUCCEEDED(s.mft->GetOutputAvailableType(0u, 0u, &new_mt)) && new_mt) {
                    (void)s.mft->SetOutputType(0u, new_mt.Get(), 0u);
                }
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                return QIV_VIDEO_STATUS_OK;
            }
            if (FAILED(hr) || !out_sample) {
                return QIV_VIDEO_STATUS_EIO;
            }

            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(out_sample->ConvertToContiguousBuffer(&buf)) || !buf) {
                return QIV_VIDEO_STATUS_EIO;
            }
            BYTE* ptr = nullptr;
            DWORD cur_len = 0u;
            if (FAILED(buf->Lock(&ptr, nullptr, &cur_len)) || ptr == nullptr) {
                return QIV_VIDEO_STATUS_EIO;
            }

            UINT32 clean_point = 0u;
            (void)out_sample->GetUINT32(MFSampleExtension_CleanPoint, &clean_point);
            const bool is_hevc = (s.codec_id == QIV_VIDEO_CODEC_ID_HEVC_ENC);
            const bool prepend_csd = (clean_point != 0u) && !s.cached_csd.empty() &&
                                     !has_annexb_sps_nal(std::span<const uint8_t>(ptr, cur_len), is_hevc);
            const size_t total_out = (prepend_csd ? s.cached_csd.size() : 0u) + static_cast<size_t>(cur_len);
            if (total_out > req.out_buffer.size() || total_out > QIV_VIDEO_MAX_COMPRESSED_BYTES) {
                (void)buf->Unlock();
                return QIV_VIDEO_STATUS_ENOSPC;
            }
            size_t off = 0u;
            if (prepend_csd) {
                std::memcpy(req.out_buffer.data(), s.cached_csd.data(), s.cached_csd.size());
                off = s.cached_csd.size();
            }
            if (cur_len > 0u) {
                std::memcpy(req.out_buffer.data() + off, ptr, cur_len);
            }
            (void)buf->Unlock();

            LONGLONG ts = 0;
            out.pts_us = (SUCCEEDED(out_sample->GetSampleTime(&ts)) && ts >= 0)
                             ? static_cast<uint64_t>(ts / 10LL)
                             : req.pts_us;
            out.out_bytes = static_cast<uint32_t>(total_out);
            out.out_flags |= QIV_VIDEO_FLAG_OUTPUT_READY;
            if (clean_point != 0u) {
                out.out_flags |= QIV_VIDEO_FLAG_KEYFRAME;
            }
            out.coded_width = s.width;
            out.coded_height = s.height;
            out.crop_right = static_cast<uint16_t>(s.width);
            out.crop_bottom = static_cast<uint16_t>(s.height);
            return QIV_VIDEO_STATUS_OK;
        }
        return QIV_VIDEO_STATUS_OK;
    }

    ~Impl() noexcept {
        ScopedComMta com;
        std::vector<std::shared_ptr<Session>> to_destroy;
        {
            std::lock_guard lock(mutex);
            shutting_down = true;
            to_destroy.reserve(sessions.size());
            for (auto& [id, sess] : sessions) {
                if (sess) {
                    if (sess->async_pump) {
                        sess->async_pump->stop();
                    }
                    to_destroy.push_back(std::move(sess));
                }
            }
            sessions.clear();
            live_sessions_count.store(0u, std::memory_order_release);
        }
        for (auto& sess : to_destroy) {
            std::lock_guard slock(sess->session_mutex);
            sess->destroy(live_surfaces_count, angle_backend);
        }
        dxgi_mgr.Reset();
        video_context1.Reset();
        video_context.Reset();
        video_device.Reset();
        context.Reset();
        device.Reset();
        mf.teardown();
    }
};

MfD3D11VideoBackend::MfD3D11VideoBackend(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

MfD3D11VideoBackend::~MfD3D11VideoBackend() = default;

bool MfD3D11VideoBackend::is_warp_or_software_adapter(const DXGI_ADAPTER_DESC1& desc) noexcept {
    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
        return true;
    }
    return desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu;
}

bool MfD3D11VideoBackend::should_release_keyed_mutex_on_error(HRESULT acquire_hr) noexcept {
    return acquire_hr == static_cast<HRESULT>(WAIT_ABANDONED);
}

bool MfD3D11VideoBackend::codec_has_d3d11_decoder_profile(
    uint32_t codec_id,
    std::span<const GUID> available_profiles) noexcept {
    auto has_guid = [&available_profiles](const GUID& target) noexcept -> bool {
        for (const GUID& g : available_profiles) {
            if (IsEqualGUID(g, target) != FALSE) {
                return true;
            }
        }
        return false;
    };
    switch (codec_id) {
        case QIV_VIDEO_CODEC_ID_AVC_DEC:
            return has_guid(kProfileH264VldNoFgt) || has_guid(kProfileH264VldFgt);
        case QIV_VIDEO_CODEC_ID_HEVC_DEC:
            return has_guid(kProfileHevcVldMain) || has_guid(kProfileHevcVldMain10);
        case QIV_VIDEO_CODEC_ID_VP9_DEC:
            return has_guid(kProfileVp9VldProfile0) || has_guid(kProfileVp9Vld10BitProfile2);
        case QIV_VIDEO_CODEC_ID_AV1_DEC:
            return has_guid(kProfileAv1VldProfile0);
        default:
            return false;
    }
}

DXGI_COLOR_SPACE_TYPE MfD3D11VideoBackend::select_dxgi_ycbcr_color_space(
    uint32_t color_aspect) noexcept {
    const bool full = (color_aspect & QIV_VIDEO_COLOR_FULL_RANGE) != 0u;
    switch (color_aspect & 0xFFu) {
        case QIV_VIDEO_COLOR_BT601:
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601
                        : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
        case QIV_VIDEO_COLOR_BT2020:
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
                        : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
        case QIV_VIDEO_COLOR_BT709:
        default:
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                        : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    }
}

std::expected<std::unique_ptr<MfD3D11VideoBackend>, std::string> MfD3D11VideoBackend::create(
    IVideoColorBufferImporter* cb_importer,
    LUID adapter_luid) {
    ScopedComMta com;
    auto impl = std::make_unique<Impl>();
    impl->angle_backend = cb_importer;

    if (!impl->mf.init()) {
        return std::unexpected("MfD3D11VideoBackend: failed loading mfplat.dll / MFStartup");
    }

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return std::unexpected("MfD3D11VideoBackend: CreateDXGIFactory1 failed");
    }
    ComPtr<IDXGIAdapter1> matched;
    DXGI_ADAPTER_DESC1 matched_desc{};
    for (UINT idx = 0u;; ++idx) {
        ComPtr<IDXGIAdapter1> cand;
        if (factory->EnumAdapters1(idx, &cand) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(cand->GetDesc1(&desc)) &&
            desc.AdapterLuid.LowPart == adapter_luid.LowPart &&
            desc.AdapterLuid.HighPart == adapter_luid.HighPart) {
            matched = std::move(cand);
            matched_desc = desc;
            break;
        }
    }
    if (!matched) {
        return std::unexpected("MfD3D11VideoBackend: unable to match AngleBackend adapter LUID");
    }
    if (is_warp_or_software_adapter(matched_desc)) {
        return std::unexpected("MfD3D11VideoBackend: software/WARP adapter rejected (using mediaswcodec fallback)");
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    const HRESULT d3d_hr = D3D11CreateDevice(
        matched.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        2u,
        D3D11_SDK_VERSION,
        &impl->device,
        &obtained,
        &impl->context);
    if (FAILED(d3d_hr) || !impl->device || !impl->context) {
        return std::unexpected("MfD3D11VideoBackend: D3D11CreateDevice(VIDEO_SUPPORT) failed");
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(impl->device.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    if (FAILED(impl->device.As(&impl->video_device)) ||
        FAILED(impl->context.As(&impl->video_context)) ||
        !impl->video_device || !impl->video_context) {
        return std::unexpected("MfD3D11VideoBackend: ID3D11VideoDevice/Context unavailable");
    }
    (void)impl->context.As(&impl->video_context1);

    if (FAILED(impl->mf.create_dxgi_mgr(&impl->reset_token, &impl->dxgi_mgr)) || !impl->dxgi_mgr) {
        return std::unexpected("MfD3D11VideoBackend: MFCreateDXGIDeviceManager failed");
    }
    if (FAILED(impl->dxgi_mgr->ResetDevice(impl->device.Get(), impl->reset_token))) {
        return std::unexpected("MfD3D11VideoBackend: IMFDXGIDeviceManager::ResetDevice failed");
    }

    impl->probe_supported_codecs();
    return std::unique_ptr<MfD3D11VideoBackend>(new MfD3D11VideoBackend(std::move(impl)));
}

uint32_t MfD3D11VideoBackend::supported_codecs_mask() const noexcept {
    return impl_ ? impl_->supported_mask : 0u;
}

int32_t MfD3D11VideoBackend::create_session(uint32_t session_id, const VideoCreateParams& params) {
    if (!impl_ || session_id == 0u) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    if ((impl_->supported_mask & qiv::video::codec_bit(params.codec_id)) == 0u) {
        return QIV_VIDEO_STATUS_ENODEV;
    }
    ScopedComMta com;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->shutting_down || impl_->sessions.contains(session_id)) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
    }

    auto s = std::make_shared<Impl::Session>();
    s->session_id = session_id;
    s->codec_id = params.codec_id;
    s->is_encoder = qiv::video::is_encoder_codec(params.codec_id);
    s->width = params.width;
    s->height = params.height;
    s->coded_width = params.width;
    s->coded_height = params.height;
    s->crop_right = static_cast<uint16_t>(params.width);
    s->crop_bottom = static_cast<uint16_t>(params.height);
    s->bitrate_bps = params.bitrate_bps;
    s->fps = (params.fps == 0u) ? 30u : params.fps;
    s->intra_period = (params.intra_period == 0u) ? s->fps : params.intra_period;
    s->color_aspect = params.color_aspect;

    if (!impl_->activate_codec_mft(params.codec_id, s->mft, s->is_async)) {
        return QIV_VIDEO_STATUS_ENODEV;
    }
    const bool cfg_ok = s->is_encoder ? impl_->configure_encoder_mft(*s) : impl_->configure_decoder_mft(*s);
    if (!cfg_ok) {
        s->destroy(impl_->live_surfaces_count, impl_->angle_backend);
        return QIV_VIDEO_STATUS_EIO;
    }

    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->shutting_down || impl_->sessions.contains(session_id)) {
            s->destroy(impl_->live_surfaces_count, impl_->angle_backend);
            return QIV_VIDEO_STATUS_EINVAL;
        }
        impl_->sessions.emplace(session_id, std::move(s));
        impl_->live_sessions_count.store(
            static_cast<uint32_t>(impl_->sessions.size()), std::memory_order_release);
    }
    return QIV_VIDEO_STATUS_OK;
}

void MfD3D11VideoBackend::destroy_session(uint32_t session_id) noexcept {
    if (!impl_) {
        return;
    }
    ScopedComMta com;
    std::shared_ptr<Impl::Session> sess;
    {
        std::lock_guard lock(impl_->mutex);
        const auto it = impl_->sessions.find(session_id);
        if (it == impl_->sessions.end()) {
            return;
        }
        sess = std::move(it->second);
        impl_->sessions.erase(it);
        impl_->live_sessions_count.store(
            static_cast<uint32_t>(impl_->sessions.size()), std::memory_order_release);
    }
    if (sess) {
        if (sess->async_pump) {
            sess->async_pump->stop();
        }
        std::lock_guard slock(sess->session_mutex);
        sess->destroy(impl_->live_surfaces_count, impl_->angle_backend);
    }
}

VideoSubmitResult MfD3D11VideoBackend::configure_session(
    uint32_t session_id,
    const VideoSubmitRequest& req) {
    VideoSubmitResult out{};
    if (!impl_) {
        out.status = QIV_VIDEO_STATUS_ENODEV;
        return out;
    }
    ScopedComMta com;
    const auto sess = impl_->find_session(session_id);
    if (!sess) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    std::lock_guard slock(sess->session_mutex);
    if (!sess->mft) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    Impl::Session& s = *sess;
    ComPtr<ICodecAPI> codec_api;
    if (s.is_encoder && SUCCEEDED(s.mft.As(&codec_api)) && codec_api) {
        if (req.bitrate_bps > 0u) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = std::clamp(req.bitrate_bps, 64'000u, 100'000'000u);
            (void)codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            s.bitrate_bps = v.ulVal;
        }
        if ((req.flags & QIV_VIDEO_FLAG_KEYFRAME) != 0u) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = 1u;
            (void)codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        }
    }
    out.status = QIV_VIDEO_STATUS_OK;
    return out;
}

VideoSubmitResult MfD3D11VideoBackend::submit_decode(
    uint32_t session_id,
    const VideoSubmitRequest& req) {
    VideoSubmitResult out{};
    if (!impl_) {
        out.status = QIV_VIDEO_STATUS_ENODEV;
        return out;
    }
    ScopedComMta com;
    const auto sess = impl_->find_session(session_id);
    if (!sess) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    std::lock_guard slock(sess->session_mutex);
    if (!sess->mft || sess->is_encoder) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    Impl::Session& s = *sess;

    if (!req.in_bytes.empty()) {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> mb;
        if (FAILED(impl_->mf.create_sample(&sample)) ||
            FAILED(impl_->mf.create_memory_buffer(static_cast<DWORD>(req.in_bytes.size()), &mb)) ||
            !sample || !mb) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        BYTE* dst = nullptr;
        if (FAILED(mb->Lock(&dst, nullptr, nullptr)) || dst == nullptr) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        std::memcpy(dst, req.in_bytes.data(), req.in_bytes.size());
        (void)mb->Unlock();
        (void)mb->SetCurrentLength(static_cast<DWORD>(req.in_bytes.size()));
        (void)sample->AddBuffer(mb.Get());
        (void)sample->SetSampleTime(static_cast<LONGLONG>(req.pts_us) * 10LL);

        if (s.is_async && s.async_pump) {
            if (!s.async_pump->consume_need_input(250u)) {
                // Drain a ready output frame first so a full async DPB never deadlocks.
                bool drain_done = false;
                if (s.async_pump->consume_have_output(10u, drain_done) && !drain_done) {
                    const int32_t prc = impl_->pull_decoder_output(s, req, out);
                    if (prc != QIV_VIDEO_STATUS_OK) {
                        out.status = prc;
                        return out;
                    }
                }
                if (!s.async_pump->consume_need_input(250u)) {
                    if ((out.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
                        out.out_flags |= QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED;
                        out.status = QIV_VIDEO_STATUS_OK;
                    } else {
                        out.status = QIV_VIDEO_STATUS_EAGAIN;
                    }
                    return out;
                }
            }
        }

        HRESULT in_hr = s.mft->ProcessInput(0u, sample.Get(), 0u);
        if (in_hr == MF_E_NOTACCEPTING) {
            // Drain one output frame and retry ProcessInput once.
            out.status = impl_->pull_decoder_output(s, req, out);
            if (out.status != QIV_VIDEO_STATUS_OK) {
                return out;
            }
            in_hr = s.mft->ProcessInput(0u, sample.Get(), 0u);
            if (in_hr == MF_E_NOTACCEPTING) {
                if ((out.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u) {
                    out.out_flags |= QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED;
                    out.status = QIV_VIDEO_STATUS_OK;
                } else {
                    out.status = QIV_VIDEO_STATUS_EAGAIN;
                }
                return out;
            }
        }
        if (FAILED(in_hr)) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
    }

    if ((out.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) == 0u) {
        if (s.is_async && s.async_pump) {
            bool drain_done = false;
            if (s.async_pump->consume_have_output(100u, drain_done) && !drain_done) {
                out.status = impl_->pull_decoder_output(s, req, out);
            }
        } else {
            out.status = impl_->pull_decoder_output(s, req, out);
        }
    }
    return out;
}

VideoSubmitResult MfD3D11VideoBackend::submit_encode(
    uint32_t session_id,
    const VideoSubmitRequest& req) {
    VideoSubmitResult out{};
    if (!impl_) {
        out.status = QIV_VIDEO_STATUS_ENODEV;
        return out;
    }
    ScopedComMta com;
    const auto sess = impl_->find_session(session_id);
    if (!sess) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    std::lock_guard slock(sess->session_mutex);
    if (!sess->mft || !sess->is_encoder) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    Impl::Session& s = *sess;

    if ((req.flags & QIV_VIDEO_FLAG_KEYFRAME) != 0u ||
        (req.bitrate_bps > 0u && req.bitrate_bps != s.bitrate_bps)) {
        ComPtr<ICodecAPI> codec_api;
        if (SUCCEEDED(s.mft.As(&codec_api)) && codec_api) {
            if (req.bitrate_bps > 0u && req.bitrate_bps != s.bitrate_bps) {
                VARIANT vb{};
                vb.vt = VT_UI4;
                vb.ulVal = std::clamp(req.bitrate_bps, 64'000u, 100'000'000u);
                (void)codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &vb);
                s.bitrate_bps = vb.ulVal;
            }
            if ((req.flags & QIV_VIDEO_FLAG_KEYFRAME) != 0u) {
                VARIANT vk{};
                vk.vt = VT_UI4;
                vk.ulVal = 1u;
                (void)codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &vk);
            }
        }
    }

    ComPtr<IMFSample> in_sample;
    if (FAILED(impl_->mf.create_sample(&in_sample)) || !in_sample) {
        out.status = QIV_VIDEO_STATUS_EIO;
        return out;
    }
    (void)in_sample->SetSampleTime(static_cast<LONGLONG>(req.pts_us) * 10LL);
    (void)in_sample->SetSampleDuration(static_cast<LONGLONG>(10'000'000ULL / std::max(1u, s.fps)));

    if ((req.flags & QIV_VIDEO_FLAG_CPU_YUV_IN) != 0u) {
        const uint32_t expected_nv12 = qiv::video::compute_nv12_size(s.width, s.height);
        if (expected_nv12 == 0u || req.in_bytes.size() < expected_nv12) {
            out.status = QIV_VIDEO_STATUS_EINVAL;
            return out;
        }
        if (!impl_->ensure_enc_nv12_pool(s, s.width, s.height)) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        ID3D11Texture2D* nv12_tex = s.enc_nv12_pool[s.enc_pool_idx % Impl::kEncNv12PoolSize].Get();
        ++s.enc_pool_idx;
        {
            std::lock_guard d3d_lock(impl_->d3d_mutex);
            impl_->context->UpdateSubresource(nv12_tex, 0u, nullptr, req.in_bytes.data(), s.width, 0u);
            impl_->context->Flush();
        }

        ComPtr<IMFMediaBuffer> dxgi_mb;
        if (FAILED(impl_->mf.create_dxgi_surface_buffer(
                __uuidof(ID3D11Texture2D), nv12_tex, 0u, FALSE, &dxgi_mb)) || !dxgi_mb) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        ComPtr<IMF2DBuffer> buf2d;
        DWORD len2d = expected_nv12;
        if (SUCCEEDED(dxgi_mb.As(&buf2d)) && buf2d) {
            (void)buf2d->GetContiguousLength(&len2d);
        }
        (void)dxgi_mb->SetCurrentLength(len2d);
        (void)in_sample->AddBuffer(dxgi_mb.Get());
    } else {
        // Zero-CPU-readback GPU Surface encode: ColorBuffer -> shared RGBA -> VideoProcessorBlt -> NV12 -> HW Encoder.
        if (impl_->angle_backend == nullptr || req.color_buffer_id == 0u) {
            out.status = QIV_VIDEO_STATUS_EINVAL;
            return out;
        }
        if (!impl_->ensure_shared_rgba_texture(s, s.width, s.height) ||
            !impl_->ensure_video_processor(s, s.width, s.height, s.width, s.height) ||
            !impl_->ensure_enc_nv12_pool(s, s.width, s.height)) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }

        ColorBufferToken tok{};
        tok.bytes = req.cb_token;
        uint32_t copied_w = 0u;
        uint32_t copied_h = 0u;
        const ColorBufferAuthResult copy_res = impl_->angle_backend->copy_color_buffer_to_video_shared(
            req.color_buffer_id, tok, s.shared_rgba_nt, copied_w, copied_h);
        if (copy_res != ColorBufferAuthResult::Ok) {
            out.status = (copy_res == ColorBufferAuthResult::AccessDenied)
                ? QIV_VIDEO_STATUS_EACCES
                : QIV_VIDEO_STATUS_ENOENT;
            return out;
        }

        ID3D11Texture2D* nv12_tex = s.enc_nv12_pool[s.enc_pool_idx % Impl::kEncNv12PoolSize].Get();
        ++s.enc_pool_idx;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC piv_desc{};
        piv_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> piv;
        if (FAILED(impl_->video_device->CreateVideoProcessorInputView(
                s.shared_rgba_tex.Get(), s.vp_enum.Get(), &piv_desc, &piv)) || !piv) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC pov_desc{};
        pov_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> pov;
        if (FAILED(impl_->video_device->CreateVideoProcessorOutputView(
                nv12_tex, s.vp_enum.Get(), &pov_desc, &pov)) || !pov) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.RGB_Range = 0u;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.YCbCr_Matrix = ((s.color_aspect & 0xFFu) == QIV_VIDEO_COLOR_BT601) ? 0u : 1u;
        out_cs.Nominal_Range = ((s.color_aspect & QIV_VIDEO_COLOR_FULL_RANGE) != 0u) ? 2u : 1u;

        RECT src_rect{0, 0, static_cast<LONG>(copied_w), static_cast<LONG>(copied_h)};
        RECT dst_rect{0, 0, static_cast<LONG>(s.width), static_cast<LONG>(s.height)};

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = piv.Get();

        const HRESULT acq_hr = s.shared_rgba_km->AcquireSync(0u, 1000u);
        if (acq_hr != S_OK) {
            if (MfD3D11VideoBackend::should_release_keyed_mutex_on_error(acq_hr)) {
                (void)s.shared_rgba_km->ReleaseSync(0u);
            }
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        HRESULT blt_hr = E_FAIL;
        {
            std::lock_guard d3d_lock(impl_->d3d_mutex);
            if (impl_->video_context1) {
                impl_->video_context1->VideoProcessorSetStreamColorSpace1(
                    s.vp.Get(), 0u, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
                impl_->video_context1->VideoProcessorSetOutputColorSpace1(
                    s.vp.Get(), MfD3D11VideoBackend::select_dxgi_ycbcr_color_space(s.color_aspect));
            } else {
                impl_->video_context->VideoProcessorSetStreamColorSpace(s.vp.Get(), 0u, &in_cs);
                impl_->video_context->VideoProcessorSetOutputColorSpace(s.vp.Get(), &out_cs);
            }
            impl_->video_context->VideoProcessorSetStreamSourceRect(s.vp.Get(), 0u, TRUE, &src_rect);
            impl_->video_context->VideoProcessorSetStreamDestRect(s.vp.Get(), 0u, TRUE, &dst_rect);
            impl_->video_context->VideoProcessorSetOutputTargetRect(s.vp.Get(), TRUE, &dst_rect);
            blt_hr = impl_->video_context->VideoProcessorBlt(s.vp.Get(), pov.Get(), 0u, 1u, &stream);
            impl_->context->Flush();
        }
        const HRESULT rel_hr = s.shared_rgba_km->ReleaseSync(0u);
        if (FAILED(blt_hr) || rel_hr != S_OK) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }

        ComPtr<IMFMediaBuffer> dxgi_mb;
        if (FAILED(impl_->mf.create_dxgi_surface_buffer(
                __uuidof(ID3D11Texture2D), nv12_tex, 0u, FALSE, &dxgi_mb)) || !dxgi_mb) {
            out.status = QIV_VIDEO_STATUS_EIO;
            return out;
        }
        ComPtr<IMF2DBuffer> buf2d;
        DWORD len2d = qiv::video::compute_nv12_size(s.width, s.height);
        if (SUCCEEDED(dxgi_mb.As(&buf2d)) && buf2d) {
            (void)buf2d->GetContiguousLength(&len2d);
        }
        (void)dxgi_mb->SetCurrentLength(len2d);
        (void)in_sample->AddBuffer(dxgi_mb.Get());
    }

    if (s.is_async && s.async_pump) {
        if (!s.async_pump->consume_need_input(500u)) {
            // Harvest an already-ready encoded frame before checking again; never discard it on backpressure.
            bool drain_done = false;
            if (s.async_pump->consume_have_output(10u, drain_done) && !drain_done) {
                const int32_t prc = impl_->pull_encoder_output(s, req, out);
                if (prc != QIV_VIDEO_STATUS_OK) {
                    out.status = prc;
                    return out;
                }
            }
            if (!s.async_pump->consume_need_input(500u)) {
                if ((out.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u && out.out_bytes > 0u) {
                    out.out_flags |= QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED;
                    out.status = QIV_VIDEO_STATUS_OK;
                } else {
                    out.status = QIV_VIDEO_STATUS_EAGAIN;
                }
                return out;
            }
        }
    }

    const HRESULT in_hr = s.mft->ProcessInput(0u, in_sample.Get(), 0u);
    if (in_hr == MF_E_NOTACCEPTING) {
        if ((out.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) != 0u && out.out_bytes > 0u) {
            out.out_flags |= QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED;
            out.status = QIV_VIDEO_STATUS_OK;
        } else {
            out.status = QIV_VIDEO_STATUS_EAGAIN;
        }
        return out;
    }
    if (FAILED(in_hr)) {
        out.status = QIV_VIDEO_STATUS_EIO;
        return out;
    }

    if ((out.out_flags & QIV_VIDEO_FLAG_OUTPUT_READY) == 0u) {
        if (s.is_async && s.async_pump) {
            bool drain_done = false;
            if (s.async_pump->consume_have_output(120u, drain_done) && !drain_done) {
                out.status = impl_->pull_encoder_output(s, req, out);
            } else {
                out.status = QIV_VIDEO_STATUS_OK;
            }
        } else {
            out.status = impl_->pull_encoder_output(s, req, out);
        }
    }
    return out;
}

VideoSubmitResult MfD3D11VideoBackend::flush_session(uint32_t session_id) {
    VideoSubmitResult out{};
    if (!impl_) {
        out.status = QIV_VIDEO_STATUS_ENODEV;
        return out;
    }
    ScopedComMta com;
    const auto sess = impl_->find_session(session_id);
    if (!sess) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    std::lock_guard slock(sess->session_mutex);
    if (!sess->mft) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    Impl::Session& s = *sess;
    (void)s.mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0u);
    if (s.async_pump) {
        s.async_pump->reset_counters();
    }
    (void)s.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0u);
    out.status = QIV_VIDEO_STATUS_OK;
    return out;
}

VideoSubmitResult MfD3D11VideoBackend::drain_session(
    uint32_t session_id,
    const VideoSubmitRequest& req) {
    VideoSubmitResult out{};
    if (!impl_) {
        out.status = QIV_VIDEO_STATUS_ENODEV;
        return out;
    }
    ScopedComMta com;
    const auto sess = impl_->find_session(session_id);
    if (!sess) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    std::lock_guard slock(sess->session_mutex);
    if (!sess->mft) {
        out.status = QIV_VIDEO_STATUS_ENOENT;
        return out;
    }
    Impl::Session& s = *sess;
    (void)s.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0u);
    (void)s.mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0u);

    if (s.is_encoder) {
        if (s.is_async && s.async_pump) {
            bool drain_done = false;
            if (s.async_pump->consume_have_output(250u, drain_done) && !drain_done) {
                out.status = impl_->pull_encoder_output(s, req, out);
            } else {
                out.status = QIV_VIDEO_STATUS_OK;
            }
        } else {
            out.status = impl_->pull_encoder_output(s, req, out);
        }
    } else {
        if (s.is_async && s.async_pump) {
            bool drain_done = false;
            if (s.async_pump->consume_have_output(250u, drain_done) && !drain_done) {
                out.status = impl_->pull_decoder_output(s, req, out);
            } else {
                out.status = QIV_VIDEO_STATUS_OK;
            }
        } else {
            out.status = impl_->pull_decoder_output(s, req, out);
        }
    }
    return out;
}

uint32_t MfD3D11VideoBackend::live_sessions() const noexcept {
    return impl_ ? impl_->live_sessions_count.load(std::memory_order_acquire) : 0u;
}

uint32_t MfD3D11VideoBackend::live_surfaces() const noexcept {
    return impl_ ? impl_->live_surfaces_count.load(std::memory_order_acquire) : 0u;
}

void MfD3D11VideoBackend::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    ScopedComMta com;
    std::vector<std::shared_ptr<Impl::Session>> to_destroy;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->shutting_down = true;
        to_destroy.reserve(impl_->sessions.size());
        for (auto& [id, sess] : impl_->sessions) {
            if (sess) {
                if (sess->async_pump) {
                    sess->async_pump->stop();
                }
                to_destroy.push_back(std::move(sess));
            }
        }
        impl_->sessions.clear();
        impl_->live_sessions_count.store(0u, std::memory_order_release);
    }
    for (auto& sess : to_destroy) {
        std::lock_guard slock(sess->session_mutex);
        sess->destroy(impl_->live_surfaces_count, impl_->angle_backend);
    }
}

} // namespace qiv::gfx
