// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/webcam_capture.hpp"

#include <Windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <limits>
#include <string>

namespace qiv::devices {

namespace {

uint8_t clamp_u8(int v) noexcept {
    if (v < 0) {
        return 0u;
    }
    if (v > 255) {
        return 255u;
    }
    return static_cast<uint8_t>(v);
}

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

std::array<char, 17> format_symlink_token(const wchar_t* symlink) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (symlink != nullptr) {
        for (const wchar_t* p = symlink; *p != L'\0'; ++p) {
            const wchar_t lower = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(*p)));
            h ^= static_cast<uint64_t>(lower & 0xFFu);
            h *= 0x100000001B3ULL;
            h ^= static_cast<uint64_t>((lower >> 8) & 0xFFu);
            h *= 0x100000001B3ULL;
        }
    }
    std::array<char, 17> hex{};
    std::snprintf(hex.data(), hex.size(), "%016llx", static_cast<unsigned long long>(h));
    return hex;
}

template <typename Fn>
Fn load_mf_proc(HMODULE mod, const char* name) noexcept {
    void* raw = reinterpret_cast<void*>(GetProcAddress(mod, name));
    return reinterpret_cast<Fn>(raw);
}

struct MfApiTable {
    using FnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
    using FnMFShutdown = HRESULT(STDAPICALLTYPE*)();
    using FnMFCreateAttributes = HRESULT(STDAPICALLTYPE*)(IMFAttributes**, UINT32);
    using FnMFCreateMediaType = HRESULT(STDAPICALLTYPE*)(IMFMediaType**);
    using FnMFEnumDeviceSources = HRESULT(STDAPICALLTYPE*)(IMFAttributes*, IMFActivate***, UINT32*);
    using FnMFCreateSourceReaderFromMediaSource =
        HRESULT(STDAPICALLTYPE*)(IMFMediaSource*, IMFAttributes*, IMFSourceReader**);

    HMODULE mfplat = nullptr;
    HMODULE mf = nullptr;
    HMODULE mfreadwrite = nullptr;
    FnMFStartup pMFStartup = nullptr;
    FnMFShutdown pMFShutdown = nullptr;
    FnMFCreateAttributes pMFCreateAttributes = nullptr;
    FnMFCreateMediaType pMFCreateMediaType = nullptr;
    FnMFEnumDeviceSources pMFEnumDeviceSources = nullptr;
    FnMFCreateSourceReaderFromMediaSource pMFCreateSourceReaderFromMediaSource = nullptr;

    bool load() noexcept {
        if (pMFStartup != nullptr) {
            return true;
        }
        mfplat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        mf = LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        mfreadwrite = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mfplat == nullptr || mf == nullptr || mfreadwrite == nullptr) {
            unload();
            return false;
        }
        pMFStartup = load_mf_proc<FnMFStartup>(mfplat, "MFStartup");
        pMFShutdown = load_mf_proc<FnMFShutdown>(mfplat, "MFShutdown");
        pMFCreateAttributes = load_mf_proc<FnMFCreateAttributes>(mfplat, "MFCreateAttributes");
        pMFCreateMediaType = load_mf_proc<FnMFCreateMediaType>(mfplat, "MFCreateMediaType");
        pMFEnumDeviceSources = load_mf_proc<FnMFEnumDeviceSources>(mf, "MFEnumDeviceSources");
        pMFCreateSourceReaderFromMediaSource = load_mf_proc<FnMFCreateSourceReaderFromMediaSource>(
            mfreadwrite, "MFCreateSourceReaderFromMediaSource");
        if (pMFStartup == nullptr || pMFShutdown == nullptr || pMFCreateAttributes == nullptr ||
            pMFCreateMediaType == nullptr || pMFEnumDeviceSources == nullptr ||
            pMFCreateSourceReaderFromMediaSource == nullptr) {
            unload();
            return false;
        }
        return true;
    }

    void unload() noexcept {
        pMFStartup = nullptr;
        pMFShutdown = nullptr;
        pMFCreateAttributes = nullptr;
        pMFCreateMediaType = nullptr;
        pMFEnumDeviceSources = nullptr;
        pMFCreateSourceReaderFromMediaSource = nullptr;
        if (mfreadwrite != nullptr) {
            FreeLibrary(mfreadwrite);
            mfreadwrite = nullptr;
        }
        if (mf != nullptr) {
            FreeLibrary(mf);
            mf = nullptr;
        }
        if (mfplat != nullptr) {
            FreeLibrary(mfplat);
            mfplat = nullptr;
        }
    }

    ~MfApiTable() { unload(); }
};

enum class CapturePixelFormat : uint8_t {
    Unknown = 0,
    NV12,
    YUY2,
    RGB32,
};

} // namespace

void convert_bgra32_to_nv12(
    const uint8_t* bgra,
    uint32_t bgra_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride,
    bool flip_vertical) noexcept {
    if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr ||
        src_w == 0u || src_h == 0u || dst_w < 2u || dst_h < 2u ||
        bgra_stride < src_w * 4u || dst_stride < dst_w) {
        return;
    }

    auto map_row = [src_h, flip_vertical](uint32_t y) noexcept -> uint32_t {
        return flip_vertical ? ((src_h - 1u) - y) : y;
    };

    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        const uint32_t sy =
            map_row(static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_h) / dst_h));
        const uint8_t* src_row = bgra + static_cast<size_t>(sy) * bgra_stride;
        uint8_t* y_row = dst_y + static_cast<size_t>(dy) * dst_stride;
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            const uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(dx) * src_w) / dst_w);
            const uint8_t b = src_row[static_cast<size_t>(sx) * 4u + 0u];
            const uint8_t g = src_row[static_cast<size_t>(sx) * 4u + 1u];
            const uint8_t r = src_row[static_cast<size_t>(sx) * 4u + 2u];
            // JFIF full-range (0..255) BT.601 RGB -> Y matching AOSP EmulatedSensor & JpegCompressor.
            const int y_val = (77 * r + 150 * g + 29 * b + 128) >> 8;
            y_row[dx] = clamp_u8(y_val);
        }
    }

    const uint32_t uv_h = dst_h / 2u;
    const uint32_t uv_w = dst_w / 2u;
    for (uint32_t cy = 0u; cy < uv_h; ++cy) {
        const uint32_t sy0 =
            map_row(static_cast<uint32_t>((static_cast<uint64_t>(cy * 2u) * src_h) / dst_h));
        const uint32_t sy1 = map_row(std::min(
            src_h - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(cy * 2u + 1u) * src_h) / dst_h)));
        const uint8_t* r0 = bgra + static_cast<size_t>(sy0) * bgra_stride;
        const uint8_t* r1 = bgra + static_cast<size_t>(sy1) * bgra_stride;
        uint8_t* uv_row = dst_uv + static_cast<size_t>(cy) * dst_stride;
        for (uint32_t cx = 0u; cx < uv_w; ++cx) {
            const uint32_t sx0 =
                static_cast<uint32_t>((static_cast<uint64_t>(cx * 2u) * src_w) / dst_w);
            const uint32_t sx1 = std::min(
                src_w - 1u,
                static_cast<uint32_t>((static_cast<uint64_t>(cx * 2u + 1u) * src_w) / dst_w));
            const int b = (static_cast<int>(r0[sx0 * 4u + 0u]) + r0[sx1 * 4u + 0u] +
                           r1[sx0 * 4u + 0u] + r1[sx1 * 4u + 0u] + 2) >> 2;
            const int g = (static_cast<int>(r0[sx0 * 4u + 1u]) + r0[sx1 * 4u + 1u] +
                           r1[sx0 * 4u + 1u] + r1[sx1 * 4u + 1u] + 2) >> 2;
            const int r = (static_cast<int>(r0[sx0 * 4u + 2u]) + r0[sx1 * 4u + 2u] +
                           r1[sx0 * 4u + 2u] + r1[sx1 * 4u + 2u] + 2) >> 2;
            // JFIF full-range (0..255) BT.601 RGB -> Cb/Cr matching AOSP EmulatedSensor & JpegCompressor.
            const int u_val = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
            const int v_val = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
            uv_row[static_cast<size_t>(cx) * 2u + 0u] = clamp_u8(u_val);
            uv_row[static_cast<size_t>(cx) * 2u + 1u] = clamp_u8(v_val);
        }
    }
}

void convert_yuy2_to_nv12(
    const uint8_t* yuy2,
    uint32_t yuy2_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride) noexcept {
    if (yuy2 == nullptr || dst_y == nullptr || dst_uv == nullptr ||
        src_w < 2u || src_h < 2u || dst_w < 2u || dst_h < 2u ||
        yuy2_stride < src_w * 2u || dst_stride < dst_w) {
        return;
    }

    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_h) / dst_h);
        const uint8_t* src_row = yuy2 + static_cast<size_t>(sy) * yuy2_stride;
        uint8_t* y_row = dst_y + static_cast<size_t>(dy) * dst_stride;
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            const uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(dx) * src_w) / dst_w);
            y_row[dx] = src_row[static_cast<size_t>(sx) * 2u];
        }
    }

    const uint32_t uv_h = dst_h / 2u;
    const uint32_t uv_w = dst_w / 2u;
    const uint32_t src_pairs = src_w / 2u;
    for (uint32_t cy = 0u; cy < uv_h; ++cy) {
        const uint32_t sy0 =
            static_cast<uint32_t>((static_cast<uint64_t>(cy * 2u) * src_h) / dst_h);
        const uint32_t sy1 = std::min(
            src_h - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(cy * 2u + 1u) * src_h) / dst_h));
        const uint8_t* r0 = yuy2 + static_cast<size_t>(sy0) * yuy2_stride;
        const uint8_t* r1 = yuy2 + static_cast<size_t>(sy1) * yuy2_stride;
        uint8_t* uv_row = dst_uv + static_cast<size_t>(cy) * dst_stride;
        for (uint32_t cx = 0u; cx < uv_w; ++cx) {
            const uint32_t sp = std::min(
                src_pairs - 1u,
                static_cast<uint32_t>((static_cast<uint64_t>(cx) * src_pairs) / uv_w));
            const size_t pair_off = static_cast<size_t>(sp) * 4u;
            const int u_avg = (static_cast<int>(r0[pair_off + 1u]) + r1[pair_off + 1u] + 1) >> 1;
            const int v_avg = (static_cast<int>(r0[pair_off + 3u]) + r1[pair_off + 3u] + 1) >> 1;
            uv_row[static_cast<size_t>(cx) * 2u + 0u] = static_cast<uint8_t>(u_avg);
            uv_row[static_cast<size_t>(cx) * 2u + 1u] = static_cast<uint8_t>(v_avg);
        }
    }
}

void scale_nv12_to_nv12(
    const uint8_t* src_y,
    const uint8_t* src_uv,
    uint32_t src_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride) noexcept {
    if (src_y == nullptr || src_uv == nullptr || dst_y == nullptr || dst_uv == nullptr ||
        src_w < 2u || src_h < 2u || dst_w < 2u || dst_h < 2u ||
        src_stride < src_w || dst_stride < dst_w) {
        return;
    }
    if (src_w == dst_w && src_h == dst_h) {
        for (uint32_t y = 0u; y < dst_h; ++y) {
            std::memcpy(
                dst_y + static_cast<size_t>(y) * dst_stride,
                src_y + static_cast<size_t>(y) * src_stride,
                dst_w);
        }
        const uint32_t uv_h = dst_h / 2u;
        for (uint32_t cy = 0u; cy < uv_h; ++cy) {
            std::memcpy(
                dst_uv + static_cast<size_t>(cy) * dst_stride,
                src_uv + static_cast<size_t>(cy) * src_stride,
                dst_w);
        }
        return;
    }
    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        const uint32_t sy = static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_h) / dst_h);
        const uint8_t* srow = src_y + static_cast<size_t>(sy) * src_stride;
        uint8_t* drow = dst_y + static_cast<size_t>(dy) * dst_stride;
        for (uint32_t dx = 0u; dx < dst_w; ++dx) {
            const uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(dx) * src_w) / dst_w);
            drow[dx] = srow[sx];
        }
    }
    const uint32_t src_uv_w = src_w / 2u;
    const uint32_t src_uv_h = src_h / 2u;
    const uint32_t dst_uv_w = dst_w / 2u;
    const uint32_t dst_uv_h = dst_h / 2u;
    for (uint32_t cy = 0u; cy < dst_uv_h; ++cy) {
        const uint32_t suy = std::min(
            src_uv_h - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(cy) * src_uv_h) / dst_uv_h));
        const uint8_t* srow = src_uv + static_cast<size_t>(suy) * src_stride;
        uint8_t* drow = dst_uv + static_cast<size_t>(cy) * dst_stride;
        for (uint32_t cx = 0u; cx < dst_uv_w; ++cx) {
            const uint32_t sux = std::min(
                src_uv_w - 1u,
                static_cast<uint32_t>((static_cast<uint64_t>(cx) * src_uv_w) / dst_uv_w));
            drow[static_cast<size_t>(cx) * 2u + 0u] = srow[static_cast<size_t>(sux) * 2u + 0u];
            drow[static_cast<size_t>(cx) * 2u + 1u] = srow[static_cast<size_t>(sux) * 2u + 1u];
        }
    }
}

std::vector<WebcamDeviceInfo> enumerate_host_webcams() noexcept {
    try {
        std::vector<WebcamDeviceInfo> result;
        MfApiTable api{};
        if (!api.load()) {
            return result;
        }

        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool com_init = SUCCEEDED(com_hr);
        if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
            return result;
        }
        struct CoUninitGuard {
            bool init = false;
            ~CoUninitGuard() {
                if (init) {
                    CoUninitialize();
                }
            }
        } com_guard{com_init};

        const HRESULT mf_hr = api.pMFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (SUCCEEDED(mf_hr)) {
            struct MfShutdownGuard {
                MfApiTable& tbl;
                ~MfShutdownGuard() { (void)tbl.pMFShutdown(); }
            } mf_guard{api};
            Microsoft::WRL::ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(api.pMFCreateAttributes(&attrs, 1u)) && attrs &&
                SUCCEEDED(attrs->SetGUID(
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
                IMFActivate** devices = nullptr;
                UINT32 count = 0u;
                if (SUCCEEDED(api.pMFEnumDeviceSources(attrs.Get(), &devices, &count)) &&
                    devices != nullptr) {
                    struct DevicesGuard {
                        IMFActivate** devs;
                        UINT32 n;
                        ~DevicesGuard() {
                            for (UINT32 j = 0u; j < n; ++j) {
                                if (devs[j] != nullptr) {
                                    devs[j]->Release();
                                }
                            }
                            CoTaskMemFree(devs);
                        }
                    } devs_guard{devices, count};
                    for (UINT32 i = 0u; i < count; ++i) {
                        if (devices[i] == nullptr) {
                            continue;
                        }
                        WCHAR* name_w = nullptr;
                        UINT32 name_len = 0u;
                        WCHAR* link_w = nullptr;
                        UINT32 link_len = 0u;
                        std::string friendly;
                        std::string id;
                        if (SUCCEEDED(devices[i]->GetAllocatedString(
                                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name_w, &name_len)) &&
                            name_w != nullptr) {
                            struct TaskMemGuard {
                                WCHAR* p;
                                ~TaskMemGuard() { CoTaskMemFree(p); }
                            } name_guard{name_w};
                            friendly = wide_to_utf8(name_w);
                        }
                        if (SUCCEEDED(devices[i]->GetAllocatedString(
                                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                &link_w, &link_len)) &&
                            link_w != nullptr) {
                            const auto token = format_symlink_token(link_w);
                            CoTaskMemFree(link_w);
                            id.assign(token.data(), 16u);
                        }
                        if (friendly.empty()) {
                            friendly = "USB Camera " + std::to_string(i + 1u);
                        }
                        if (!id.empty()) {
                            result.push_back(WebcamDeviceInfo{std::move(id), std::move(friendly)});
                        }
                    }
                }
            }
        }
        return result;
    } catch (...) {
        return {};
    }
}

struct WebcamCaptureSession::Impl {
    MfApiTable api{};
    bool mf_started = false;
    Microsoft::WRL::ComPtr<IMFMediaSource> media_source;
    Microsoft::WRL::ComPtr<IMFSourceReader> reader;
    CapturePixelFormat format = CapturePixelFormat::Unknown;
    uint32_t src_w = 0u;
    uint32_t src_h = 0u;
    int32_t default_stride = 0;

    void close() noexcept {
        reader.Reset();
        if (media_source) {
            (void)media_source->Shutdown();
            media_source.Reset();
        }
        format = CapturePixelFormat::Unknown;
        src_w = 0u;
        src_h = 0u;
        default_stride = 0;
        if (mf_started && api.pMFShutdown != nullptr) {
            (void)api.pMFShutdown();
            mf_started = false;
        }
    }

    ~Impl() { close(); }
};

WebcamCaptureSession::WebcamCaptureSession() : impl_(std::make_unique<Impl>()) {}
WebcamCaptureSession::~WebcamCaptureSession() { close(); }

bool WebcamCaptureSession::is_open() const noexcept {
    return impl_ && impl_->reader != nullptr;
}

void WebcamCaptureSession::close() noexcept {
    if (impl_) {
        impl_->close();
    }
}

bool WebcamCaptureSession::open(
    std::string_view preferred_id,
    uint32_t req_w,
    uint32_t req_h) noexcept {
    close();
    if (!impl_->api.load()) {
        return false;
    }
    if (FAILED(impl_->api.pMFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        return false;
    }
    impl_->mf_started = true;

    Microsoft::WRL::ComPtr<IMFAttributes> enum_attrs;
    if (FAILED(impl_->api.pMFCreateAttributes(&enum_attrs, 1u)) || !enum_attrs ||
        FAILED(enum_attrs->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
        close();
        return false;
    }

    IMFActivate** devices = nullptr;
    UINT32 count = 0u;
    if (FAILED(impl_->api.pMFEnumDeviceSources(enum_attrs.Get(), &devices, &count)) ||
        devices == nullptr || count == 0u) {
        if (devices != nullptr) {
            CoTaskMemFree(devices);
        }
        close();
        return false;
    }

    UINT32 chosen_idx = UINT32_MAX;
    for (UINT32 i = 0u; i < count; ++i) {
        if (devices[i] == nullptr) {
            continue;
        }
        if (preferred_id.empty()) {
            chosen_idx = i;
            break;
        }
        WCHAR* link_w = nullptr;
        UINT32 link_len = 0u;
        if (SUCCEEDED(devices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link_w, &link_len)) &&
            link_w != nullptr) {
            const auto token = format_symlink_token(link_w);
            CoTaskMemFree(link_w);
            if (std::string_view(token.data(), 16u) == preferred_id) {
                chosen_idx = i;
                break;
            }
        }
    }

    HRESULT activate_hr = E_FAIL;
    if (chosen_idx < count) {
        activate_hr = devices[chosen_idx]->ActivateObject(
            __uuidof(IMFMediaSource),
            reinterpret_cast<void**>(impl_->media_source.GetAddressOf()));
    }
    for (UINT32 i = 0u; i < count; ++i) {
        if (devices[i] != nullptr) {
            devices[i]->Release();
        }
    }
    CoTaskMemFree(devices);

    if (FAILED(activate_hr) || !impl_->media_source) {
        close();
        return false;
    }

    Microsoft::WRL::ComPtr<IMFAttributes> reader_attrs;
    if (SUCCEEDED(impl_->api.pMFCreateAttributes(&reader_attrs, 1u)) && reader_attrs) {
        (void)reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    if (FAILED(impl_->api.pMFCreateSourceReaderFromMediaSource(
            impl_->media_source.Get(), reader_attrs.Get(), &impl_->reader)) ||
        !impl_->reader) {
        close();
        return false;
    }

    // Enumerate native UVC media types to pick the highest-quality native resolution closest to
    // req_w x req_h (>= 640x480 preferred over tiny index-0 modes like 160x120) before configuring
    // the decoded output subtype.
    const uint32_t target_w = (req_w >= 320u) ? req_w : 1280u;
    const uint32_t target_h = (req_h >= 240u) ? req_h : 720u;
    const int64_t target_area = static_cast<int64_t>(target_w) * static_cast<int64_t>(target_h);
    uint32_t best_w = target_w;
    uint32_t best_h = target_h;
    int64_t best_score = std::numeric_limits<int64_t>::min();
    Microsoft::WRL::ComPtr<IMFMediaType> best_native_mt;
    for (DWORD idx = 0u; idx < 128u; ++idx) {
        Microsoft::WRL::ComPtr<IMFMediaType> nat_mt;
        const HRESULT hr = impl_->reader->GetNativeMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), idx, &nat_mt);
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !nat_mt) {
            break;
        }
        UINT32 nw = 0u;
        UINT32 nh = 0u;
        if (FAILED(MFGetAttributeSize(nat_mt.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) ||
            nw < 160u || nh < 120u || nw > 1920u || nh > 1080u) {
            continue;
        }
        UINT32 fps_num = 30u;
        UINT32 fps_den = 1u;
        (void)MFGetAttributeRatio(nat_mt.Get(), MF_MT_FRAME_RATE, &fps_num, &fps_den);
        const uint32_t fps = (fps_den > 0u) ? (fps_num / fps_den) : 0u;
        GUID subtype{};
        (void)nat_mt->GetGUID(MF_MT_SUBTYPE, &subtype);

        const int64_t area = static_cast<int64_t>(nw) * static_cast<int64_t>(nh);
        const int64_t diff = std::abs(area - target_area);
        int64_t score = -diff;
        if (nw >= 640u && nh >= 480u) {
            score += 5000000LL;
        }
        if (fps >= 24u) {
            score += 2000000LL;
        } else if (fps >= 15u) {
            score += 1000000LL;
        }
        if (subtype == MFVideoFormat_NV12) {
            score += 300000LL;
        } else if (subtype == MFVideoFormat_YUY2 || subtype == MFVideoFormat_MJPG) {
            score += 200000LL;
        } else if (subtype == MFVideoFormat_RGB32) {
            score += 100000LL;
        }
        if (score > best_score) {
            best_score = score;
            best_w = nw;
            best_h = nh;
            best_native_mt = nat_mt;
        }
    }
    if (best_native_mt) {
        (void)impl_->reader->SetCurrentMediaType(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, best_native_mt.Get());
    }

    const GUID kPreferredSubtypes[] = {
        MFVideoFormat_NV12,
        MFVideoFormat_YUY2,
        MFVideoFormat_RGB32,
    };
    const CapturePixelFormat kPreferredEnums[] = {
        CapturePixelFormat::NV12,
        CapturePixelFormat::YUY2,
        CapturePixelFormat::RGB32,
    };

    bool negotiated = false;
    for (size_t i = 0u; i < 3u && !negotiated; ++i) {
        // Attempt 1: best native resolution + JFIF full-range (0..255) nominal range.
        // Attempt 2: best native resolution with default nominal range.
        // Attempt 3: driver's current native resolution with subtype conversion only.
        for (int pass = 0; pass < 3; ++pass) {
            Microsoft::WRL::ComPtr<IMFMediaType> mt;
            if (FAILED(impl_->api.pMFCreateMediaType(&mt)) || !mt) {
                continue;
            }
            (void)mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            (void)mt->SetGUID(MF_MT_SUBTYPE, kPreferredSubtypes[i]);
            if (pass < 2 && best_w > 0u && best_h > 0u) {
                (void)MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, best_w, best_h);
            }
            if (pass == 0 && kPreferredEnums[i] != CapturePixelFormat::RGB32) {
                (void)mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
            }
            if (SUCCEEDED(impl_->reader->SetCurrentMediaType(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get()))) {
                impl_->format = kPreferredEnums[i];
                negotiated = true;
                break;
            }
        }
    }

    if (!negotiated) {
        close();
        return false;
    }

    auto refresh_media_type = [&]() noexcept -> bool {
        Microsoft::WRL::ComPtr<IMFMediaType> active_mt;
        if (FAILED(impl_->reader->GetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &active_mt)) ||
            !active_mt) {
            return false;
        }
        GUID subtype{};
        if (SUCCEEDED(active_mt->GetGUID(MF_MT_SUBTYPE, &subtype))) {
            if (subtype == MFVideoFormat_NV12) {
                impl_->format = CapturePixelFormat::NV12;
            } else if (subtype == MFVideoFormat_YUY2) {
                impl_->format = CapturePixelFormat::YUY2;
            } else if (subtype == MFVideoFormat_RGB32) {
                impl_->format = CapturePixelFormat::RGB32;
            } else {
                return false;
            }
        }
        UINT32 actual_w = 0u;
        UINT32 actual_h = 0u;
        if (FAILED(MFGetAttributeSize(active_mt.Get(), MF_MT_FRAME_SIZE, &actual_w, &actual_h)) ||
            actual_w < 2u || actual_h < 2u) {
            return false;
        }
        impl_->src_w = actual_w;
        impl_->src_h = actual_h;
        UINT32 raw_stride = 0u;
        if (SUCCEEDED(active_mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) {
            impl_->default_stride = static_cast<int32_t>(raw_stride);
        } else if (impl_->format == CapturePixelFormat::NV12) {
            impl_->default_stride = static_cast<int32_t>(actual_w);
        } else if (impl_->format == CapturePixelFormat::YUY2) {
            impl_->default_stride = static_cast<int32_t>(actual_w * 2u);
        } else {
            impl_->default_stride = static_cast<int32_t>(actual_w * 4u);
        }
        return true;
    };

    if (!refresh_media_type()) {
        close();
        return false;
    }

    return true;
}

bool WebcamCaptureSession::read_frame_nv12(
    uint8_t* dst_nv12,
    size_t dst_capacity,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride,
    bool& fatal_error) noexcept {
    fatal_error = false;
    if (!is_open() || dst_nv12 == nullptr || dst_w < 2u || dst_h < 2u || dst_stride < dst_w) {
        return false;
    }
    const size_t needed =
        static_cast<size_t>(dst_stride) * dst_h + static_cast<size_t>(dst_stride) * (dst_h / 2u);
    if (dst_capacity < needed) {
        return false;
    }

    DWORD stream_idx = 0u;
    DWORD stream_flags = 0u;
    LONGLONG timestamp = 0;
    Microsoft::WRL::ComPtr<IMFSample> sample;
    const HRESULT hr = impl_->reader->ReadSample(
        static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
        0u,
        &stream_idx,
        &stream_flags,
        &timestamp,
        &sample);
    if (FAILED(hr) || (stream_flags & MF_SOURCE_READERF_ERROR) != 0u ||
        (stream_flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0u) {
        fatal_error = true;
        return false;
    }
    if ((stream_flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0u) {
        Microsoft::WRL::ComPtr<IMFMediaType> active_mt;
        if (SUCCEEDED(impl_->reader->GetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &active_mt)) &&
            active_mt) {
            GUID subtype{};
            if (SUCCEEDED(active_mt->GetGUID(MF_MT_SUBTYPE, &subtype))) {
                if (subtype == MFVideoFormat_NV12) {
                    impl_->format = CapturePixelFormat::NV12;
                } else if (subtype == MFVideoFormat_YUY2) {
                    impl_->format = CapturePixelFormat::YUY2;
                } else if (subtype == MFVideoFormat_RGB32) {
                    impl_->format = CapturePixelFormat::RGB32;
                }
            }
            UINT32 actual_w = 0u;
            UINT32 actual_h = 0u;
            if (SUCCEEDED(MFGetAttributeSize(active_mt.Get(), MF_MT_FRAME_SIZE, &actual_w, &actual_h)) &&
                actual_w >= 2u && actual_h >= 2u) {
                impl_->src_w = actual_w;
                impl_->src_h = actual_h;
            }
            UINT32 raw_stride = 0u;
            if (SUCCEEDED(active_mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) {
                impl_->default_stride = static_cast<int32_t>(raw_stride);
            } else if (impl_->format == CapturePixelFormat::NV12) {
                impl_->default_stride = static_cast<int32_t>(impl_->src_w);
            } else if (impl_->format == CapturePixelFormat::YUY2) {
                impl_->default_stride = static_cast<int32_t>(impl_->src_w * 2u);
            } else {
                impl_->default_stride = static_cast<int32_t>(impl_->src_w * 4u);
            }
        }
    }
    if (!sample) {
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) {
        return false;
    }

    uint8_t* dst_y = dst_nv12;
    uint8_t* dst_uv = dst_nv12 + static_cast<size_t>(dst_stride) * dst_h;

    BYTE* data = nullptr;
    DWORD max_len = 0u;
    DWORD cur_len = 0u;
    if (FAILED(buf->Lock(&data, &max_len, &cur_len)) || data == nullptr || cur_len == 0u) {
        return false;
    }

    const uint32_t stride =
        static_cast<uint32_t>(impl_->default_stride < 0 ? -impl_->default_stride : impl_->default_stride);
    const bool bottom_up = (impl_->default_stride < 0);
    bool ok = false;
    if (impl_->format == CapturePixelFormat::NV12) {
        const size_t y_bytes = static_cast<size_t>(stride) * impl_->src_h;
        const size_t uv_bytes = static_cast<size_t>(stride) * (impl_->src_h / 2u);
        if (stride >= impl_->src_w && cur_len >= y_bytes + uv_bytes) {
            scale_nv12_to_nv12(
                data, data + y_bytes, stride, impl_->src_w, impl_->src_h,
                dst_y, dst_uv, dst_w, dst_h, dst_stride);
            ok = true;
        }
    } else if (impl_->format == CapturePixelFormat::YUY2) {
        if (stride >= impl_->src_w * 2u && cur_len >= static_cast<size_t>(stride) * impl_->src_h) {
            convert_yuy2_to_nv12(
                data, stride, impl_->src_w, impl_->src_h,
                dst_y, dst_uv, dst_w, dst_h, dst_stride);
            ok = true;
        }
    } else if (impl_->format == CapturePixelFormat::RGB32) {
        if (stride >= impl_->src_w * 4u && cur_len >= static_cast<size_t>(stride) * impl_->src_h) {
            convert_bgra32_to_nv12(
                data, stride, impl_->src_w, impl_->src_h,
                dst_y, dst_uv, dst_w, dst_h, dst_stride, bottom_up);
            ok = true;
        }
    }

    (void)buf->Unlock();
    return ok;
}

} // namespace qiv::devices
